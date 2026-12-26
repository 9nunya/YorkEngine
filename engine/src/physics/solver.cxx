#include "engine/physics/detail/solver.hxx"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

#include <glm/gtx/norm.hpp>

#include "engine/physics/detail/collision.hxx"
#include "engine/physics/detail/queries.hxx"

namespace york::engine::physics::detail {
    namespace {
        glm::mat3 worldInverseInertia(const RigidBody &body) {
            const glm::mat3 rotation = glm::mat3_cast(body.worldPose.rotation);
            return rotation * body.inverseInertiaLocal * glm::transpose(rotation);
        }

        glm::vec3 worldCenterOfMass(const RigidBody &body) {
            return body.worldPose.transformPoint(body.massProperties.center);
        }

        glm::vec3 velocityAtOffset(const RigidBody &body, glm::vec3 offset) {
            return body.linearVelocity + glm::cross(body.angularVelocity, offset);
        }

        // Poses do not change during velocity iterations: compute inertia and
        // contact offsets once per substep, not once per impulse per iteration.
        struct PreparedContact {
            glm::mat3 angularImpulseA;
            glm::mat3 angularImpulseB;
            glm::mat3 effectiveMass;
            glm::vec3 offsetA;
            glm::vec3 offsetB;
            glm::vec3 normalAngularA;
            glm::vec3 normalAngularB;
            float normalMass;
            glm::vec3 normalResponse; // K n: relative point velocity per unit normal impulse
        };

        // Matrix representation of cross(offset, vector).
        glm::mat3 crossMatrix(glm::vec3 offset) {
            return {{0.0f, offset.z, -offset.y}, {-offset.z, 0.0f, offset.x},
                    {offset.y, -offset.x, 0.0f}};
        }

        float inverseEffectiveMass(const PreparedContact &prepared, glm::vec3 direction) {
            return glm::dot(direction, prepared.effectiveMass * direction);
        }

        void applyContactImpulse(RigidBody &a, RigidBody &b, const PreparedContact &prepared,
                                 glm::vec3 impulse) {
            // Static and kinematic bodies are shared read-only across islands.
            if (a.mode == BodyMode::Dynamic) {
                a.linearVelocity -= impulse * a.inverseMass;
                a.angularVelocity -= prepared.angularImpulseA * impulse;
            }
            if (b.mode == BodyMode::Dynamic) {
                b.linearVelocity += impulse * b.inverseMass;
                b.angularVelocity += prepared.angularImpulseB * impulse;
            }
        }

        const SolverMassFrame &massFrame(const RigidBody &body, SubstepCache &scratch) {
            auto &frame = scratch.massFrames[body.solverIndex];
            auto &ready = scratch.massFrameReady[body.solverIndex];
            if (!ready) {
                frame = {worldInverseInertia(body), worldCenterOfMass(body)};
                ready = 1;
            }
            return frame;
        }

        // Below these a job is over before a second thread has joined it.
        constexpr std::size_t kParallelBodies = 96;
        constexpr std::size_t kParallelContacts = 64;

        std::vector<PreparedContact> prepareContacts(const std::vector<Contact> &contactsFound,
                                                      SubstepCache &scratch, Workers &workers) {
            std::vector<PreparedContact> prepared(contactsFound.size());
            // The frames are shared between contacts: all there before any thread reads one.
            for (const Contact &contact : contactsFound) {
                massFrame(*contact.a, scratch);
                massFrame(*contact.b, scratch);
            }
            const auto prepare = [&](const Contact &contact, PreparedContact &item) {
                const auto &a = massFrame(*contact.a, scratch);
                const auto &b = massFrame(*contact.b, scratch);
                item.offsetA = contact.point - a.center;
                item.offsetB = contact.point - b.center;
                const glm::mat3 crossA = crossMatrix(item.offsetA);
                const glm::mat3 crossB = crossMatrix(item.offsetB);
                item.angularImpulseA = a.inertia * crossA;
                item.angularImpulseB = b.inertia * crossB;
                // K maps an impulse to the resulting relative point velocity.
                item.effectiveMass = glm::mat3{contact.a->inverseMass + contact.b->inverseMass} -
                                     crossA * item.angularImpulseA - crossB * item.angularImpulseB;
                item.normalMass = inverseEffectiveMass(item, contact.normal);
                if (scratch.options.contactResponse) item.normalResponse = item.effectiveMass * contact.normal;
                item.normalAngularA = item.angularImpulseA * contact.normal;
                item.normalAngularB = item.angularImpulseB * contact.normal;
            };
            const auto range = [&](const std::size_t begin, const std::size_t end) {
                for (std::size_t index = begin; index < end; ++index)
                    prepare(contactsFound[index], prepared[index]);
            };
            if (contactsFound.size() >= kParallelContacts)
                workers.parallelFor(contactsFound.size(), range);
            else
                range(0, contactsFound.size());
            return prepared;
        }

        void integrateBody(RigidBody &body, glm::vec3 gravity, float deltaTime) {
            if (body.mode == BodyMode::Static || body.sleeping)
                return;

            if (body.mode == BodyMode::Dynamic) {
                body.linearVelocity += (gravity + body.force * body.inverseMass) * deltaTime;
                // Zero torque adds exactly zero, and zero damping divides by exactly one.
                if (body.torque != glm::vec3{0.0f})
                    body.angularVelocity += worldInverseInertia(body) * body.torque * deltaTime;
                if (body.linearDamping != 0.0f)
                    body.linearVelocity /= 1.0f + body.linearDamping * deltaTime;
                if (body.angularDamping != 0.0f)
                    body.angularVelocity /= 1.0f + body.angularDamping * deltaTime;
            }

            // Integrate the center of mass, then recover the body's origin after rotation.
            const glm::vec3 nextCenter = worldCenterOfMass(body) + body.linearVelocity * deltaTime;
            const glm::quat angularVelocity{0.0f, body.angularVelocity.x,
                                            body.angularVelocity.y, body.angularVelocity.z};
            body.worldPose.rotation = glm::normalize(body.worldPose.rotation +
                (angularVelocity * body.worldPose.rotation) * (0.5f * deltaTime));
            body.worldPose.position = nextCenter - body.worldPose.rotation * body.massProperties.center;
        }

        using BodyPair = std::pair<const RigidBody *, const RigidBody *>;

        // Dense solver indices are stable for a tick. Rebuild the blocked
        // pairs only when a joint breaks between substeps.
        class SuppressedPairs {
        public:
            SuppressedPairs(SubstepCache &scratch, const std::vector<SolverConstraint *> &constraints)
                : pairs_{scratch.suppressed} {
                if (!scratch.filtersDirty) return;
                scratch.suppressed.clear();
                scratch.suppressed.reserve(constraints.size());
                for (const auto *joint : constraints)
                    if (!joint->broken && !joint->collideConnected)
                        scratch.suppressed.push_back(key(joint->a, joint->b));
                std::sort(scratch.suppressed.begin(), scratch.suppressed.end());
                scratch.filtersDirty = false;
            }
            [[nodiscard]] bool contains(const RigidBody *a, const RigidBody *b) const {
                return std::binary_search(pairs_.begin(), pairs_.end(), key(a, b));
            }
        private:
            static std::uint64_t key(const RigidBody *a, const RigidBody *b) {
                const auto [lo, hi] = std::minmax(a->solverIndex, b->solverIndex);
                return (std::uint64_t{lo} << 32) | hi;
            }
            const std::vector<std::uint64_t> &pairs_;
        };

        // The previous substep's contacts grouped by body pair (each group in
        // cache order), so per-pair lookups need not scan the whole cache.
        class CacheIndex {
        public:
            explicit CacheIndex(const ContactCache &cache) : cache_{cache} {
                // Open-addressed table of pair -> first cached contact, with `next_`
                // chaining the rest of the pair in cache order (filled back to front).
                std::size_t capacity = 16;
                while (capacity < cache.size() * 2) capacity <<= 1;
                mask_ = capacity - 1;
                heads_.assign(capacity, kEmpty);
                next_.assign(cache.size(), kEmpty);
                for (std::size_t index = cache.size(); index-- > 0;) {
                    const BodyPair pair = key(cache[index]);
                    std::size_t slot = hash(pair) & mask_;
                    while (heads_[slot] != kEmpty && !(key(cache[heads_[slot]]) == pair)) slot = (slot + 1) & mask_;
                    next_[index] = heads_[slot];
                    heads_[slot] = index;
                }
            }
            // Calls visit(contact) for each cached contact between a and b, in cache order.
            template <typename Visit>
            void forPair(const RigidBody *a, const RigidBody *b, Visit &&visit) const {
                const BodyPair wanted{a, b};
                std::size_t slot = hash(wanted) & mask_;
                while (heads_[slot] != kEmpty) {
                    if (key(cache_[heads_[slot]]) == wanted) {
                        for (std::size_t at = heads_[slot]; at != kEmpty; at = next_[at]) visit(cache_[at]);
                        return;
                    }
                    slot = (slot + 1) & mask_;
                }
            }
        private:
            static constexpr std::size_t kEmpty = ~std::size_t{0};
            static BodyPair key(const Contact &contact) { return {contact.a, contact.b}; }
            static std::size_t hash(const BodyPair &pair) {
                const auto x = reinterpret_cast<std::uintptr_t>(pair.first) * 0x9E3779B97F4A7C15ull;
                const auto y = reinterpret_cast<std::uintptr_t>(pair.second) * 0xC2B2AE3D27D4EB4Full;
                return static_cast<std::size_t>((x ^ (y >> 29)) >> 17);
            }
            const ContactCache &cache_;
            std::size_t mask_{};
            std::vector<std::size_t> heads_;
            std::vector<std::size_t> next_;
        };

        void preventStaticTunneling(const std::vector<SolverBody> &bodies,
                                    const std::vector<PFrame> &previousPoses,
                                    const SuppressedPairs &suppressed) {
            for (std::size_t index = 0; index < bodies.size(); ++index) {
                RigidBody &body = *bodies[index].body;
                if (body.mode != BodyMode::Dynamic || body.sleeping || !body.continuousCollision)
                    continue;
                const Collider &sphere = body.colliders.front();
                const float radius = std::get<Shapes::Sphere>(sphere.geometry).radius;
                const glm::vec3 start = previousPoses[index].position;
                const glm::vec3 displacement = body.worldPose.position - start;
                const float length = glm::length(displacement);
                if (length < 1e-8f)
                    continue;
                const glm::vec3 direction = displacement / length;
                float firstDistance = length;
                glm::vec3 hitNormal{};
                const Collider *hitCollider = nullptr;
                for (const SolverBody &otherEntry : bodies) {
                    const RigidBody &other = *otherEntry.body;
                    if (other.mode != BodyMode::Static || suppressed.contains(&body, &other))
                        continue;
                    for (const Collider &target : other.colliders) {
                        if (sphere.filter.sensor || target.filter.sensor ||
                            (sphere.filter.group != 0 && sphere.filter.group == target.filter.group) ||
                            !(sphere.filter.category & target.filter.mask) ||
                            !(target.filter.category & sphere.filter.mask))
                            continue;
                        const auto hit = sweepSphereCollider(target, other.worldPose, start, radius,
                                                             direction, firstDistance);
                        if (!hit || glm::dot(direction, hit->normal) >= 0.0f)
                            continue;
                        firstDistance = hit->distance;
                        hitNormal = hit->normal;
                        hitCollider = &target;
                    }
                }
                if (!hitCollider)
                    continue;
                // Stop slightly inside the surface so the discrete manifold remains
                // available to friction, warm starting, and contact notifications.
                body.worldPose.position = start + direction * std::min(length, firstDistance + 1e-4f);
                const float normalVelocity = glm::dot(body.linearVelocity, hitNormal);
                if (normalVelocity < 0.0f) {
                    const float restitution = std::max(sphere.material.restitution, hitCollider->material.restitution);
                    body.linearVelocity -= hitNormal * normalVelocity * (1.0f + restitution);
                }
            }
        }

        std::vector<Contact> findContacts(const std::vector<SolverBody> &bodies, SolverDiagnostics &diagnostics,
                                          const SuppressedPairs &suppressed, Workers &workers,
                                          bool useSimd, const CacheIndex &cache, SubstepCache &scratch) {
            auto &pointers = scratch.pointers;
            bool firstStep = scratch.byBody.empty();
            if (!firstStep && (scratch.pointers.size() != bodies.size() ||
                               !std::equal(bodies.begin(), bodies.end(), scratch.pointers.begin(),
                                           [](const SolverBody &entry, const RigidBody *pointer) { return entry.body == pointer; })))
                firstStep = true; // the body list changed without an epoch bump: rebuild
            if (firstStep) {
                ++scratch.staticRebuilds;
                scratch.builtEpoch = scratch.epoch;
                pointers.clear();
                pointers.reserve(bodies.size());
                scratch.movingBounds.clear();
                std::size_t count = 0;
                for (const auto &entry : bodies) count += entry.body->colliders.size();
                scratch.boxes.resize(count);
                scratch.byBody.resize(bodies.size());
                std::size_t offset = 0;
                for (const auto &entry : bodies) {
                    const auto &body = *entry.body;
                    const auto index = pointers.size();
                    auto slice = std::span{scratch.boxes}.subspan(offset, body.colliders.size());
                    for (std::size_t i = 0; i < slice.size(); ++i)
                        slice[i] = bounds(body.colliders[i], body.worldPose);
                    scratch.byBody[index] = slice;
                    if (body.mode != BodyMode::Static && !slice.empty())
                        scratch.movingBounds.emplace_back(index, offset);
                    offset += slice.size();
                    pointers.push_back(entry.body);
                }
                scratch.staticBroadphase.refresh(pointers, scratch.byBody);
            } else {
                const auto refit = [&](const std::size_t begin, const std::size_t end) {
                    for (std::size_t moving = begin; moving < end; ++moving) {
                        const auto [index, offset] = scratch.movingBounds[moving];
                        const auto &body = *pointers[index];
                        auto slice = std::span{scratch.boxes}.subspan(offset, body.colliders.size());
                        for (std::size_t i = 0; i < slice.size(); ++i)
                            slice[i] = bounds(body.colliders[i], body.worldPose);
                    }
                };
                if (scratch.movingBounds.size() >= kParallelBodies)
                    workers.parallelFor(scratch.movingBounds.size(), refit);
                else
                    refit(0, scratch.movingBounds.size());
            }
            const auto candidates = scratch.staticBroadphase.active()
                ? scratch.staticBroadphase.pairs(scratch.byBody)
                : candidatePairs(pointers, useSimd, false, scratch.byBody);
            diagnostics.candidatePairs += candidates.size();
            const auto processPair = [&](std::size_t index, std::vector<Contact> &output) {
                const auto [first, second] = candidates[index];
                const RigidBody *a = bodies[first].body;
                const RigidBody *b = bodies[second].body;
                if (suppressed.contains(a, b)) return;
                const auto inactive = [](const RigidBody &body) {
                    return body.mode == BodyMode::Static ||
                           (body.mode == BodyMode::Dynamic && body.sleeping) ||
                           (body.mode == BodyMode::Kinematic &&
                            glm::length2(body.linearVelocity) == 0.0f && glm::length2(body.angularVelocity) == 0.0f);
                };
                bool reused = false;
                if (inactive(*a) && inactive(*b)) {
                    // Neither pose changed, so the old manifold remains valid.
                    cache.forPair(a, b, [&](const Contact &contact) {
                        output.push_back(contact);
                        reused = true;
                    });
                }
                // A new or teleported static body may overlap a sleeping one.
                if (!reused)
                    contacts(*bodies[first].body, *bodies[second].body, output,
                             scratch.byBody[first], scratch.byBody[second]);
            };
            std::vector<Contact> result;
            // Small scenes are cheaper without thread scheduling and per-pair buffers.
            if (workers.count() == 1 || candidates.size() < 32) {
                for (std::size_t index = 0; index < candidates.size(); ++index)
                    processPair(index, result);
            } else {
                // A bounded number of contiguous batches instead of one heap
                // vector per pair. Each task writes only its own reusable
                // buffer. Merge by batch index to retain serial contact order.
                const std::size_t size = candidates.size();
                const std::size_t maxBatches = static_cast<std::size_t>(workers.count()) * 8;
                const std::size_t grain = std::max<std::size_t>(4, (size + maxBatches - 1) / maxBatches);
                const std::size_t batchCount = (size + grain - 1) / grain;
                auto &batches = scratch.collisionBatches;
                if (batches.size() < batchCount)
                    batches.resize(batchCount);
                workers.parallelFor(batchCount, [&](std::size_t begin, std::size_t end) {
                    for (std::size_t batch = begin; batch < end; ++batch) {
                        auto &output = batches[batch];
                        output.clear();
                        const auto first = batch * grain;
                        const auto last = std::min(first + grain, size);
                        for (auto index = first; index < last; ++index)
                            processPair(index, output);
                    }
                });
                std::size_t count = 0;
                for (std::size_t batch = 0; batch < batchCount; ++batch)
                    count += batches[batch].size();
                result.reserve(count);
                for (std::size_t batch = 0; batch < batchCount; ++batch)
                    result.insert(result.end(), batches[batch].begin(), batches[batch].end());
            }
            return result;
        }

        void warmStart(std::vector<Contact> &contactsFound, const ContactCache &cache,
                       const CacheIndex &cacheIndex, const std::vector<PreparedContact> &prepared) {
            // Reuse the narrowphase index instead of hashing every manifold again.
            std::vector<bool> used(cache.size(), false);
            for (std::size_t contactIndex = 0; contactIndex < contactsFound.size(); ++contactIndex) {
                Contact &contact = contactsFound[contactIndex];
                contact.localPointA = contact.a->worldPose.inverse().transformPoint(contact.point);
                contact.localPointB = contact.b->worldPose.inverse().transformPoint(contact.point);
                float bestDistance = 0.02f * 0.02f * 2.0f;
                std::size_t best = cache.size();
                cacheIndex.forPair(contact.a, contact.b, [&](const Contact &previous) {
                    if (previous.colliderA != contact.colliderA || previous.colliderB != contact.colliderB) return;
                    const std::size_t index = &previous - cache.data();
                    if (used[index] || glm::dot(previous.normal, contact.normal) < 0.95f) return;
                    const float distance = glm::length2(previous.localPointA - contact.localPointA) +
                                           glm::length2(previous.localPointB - contact.localPointB);
                    // The old chain visited the newest contact first on ties.
                    if (distance < bestDistance || (distance == bestDistance && index > best)) {
                        bestDistance = distance;
                        best = index;
                    }
                });
                if (best == cache.size())
                    continue;
                used[best] = true;
                contact.normalImpulse = cache[best].normalImpulse;
                contact.frictionImpulse = cache[best].frictionImpulse - contact.normal *
                    glm::dot(cache[best].frictionImpulse, contact.normal);
                applyContactImpulse(*contact.a, *contact.b, prepared[contactIndex],
                                    contact.normal * contact.normalImpulse + contact.frictionImpulse);
            }
        }

        std::vector<float> restitutionTargets(const std::vector<Contact> &contactsFound,
                                              const std::vector<PreparedContact> &prepared) {
            std::vector<float> targets;
            targets.reserve(contactsFound.size());
            for (std::size_t index = 0; index < contactsFound.size(); ++index) {
                const Contact &contact = contactsFound[index];
                // Without restitution the target is +0 for every finite velocity.
                if (contact.restitution == 0.0f) {
                    targets.push_back(0.0f);
                    continue;
                }
                const auto &offsets = prepared[index];
                const glm::vec3 relative = velocityAtOffset(*contact.b, offsets.offsetB) -
                                           velocityAtOffset(*contact.a, offsets.offsetA);
                const float normalVelocity = glm::dot(relative, contact.normal);
                targets.push_back(normalVelocity < -1.0f ? -contact.restitution * normalVelocity : 0.0f);
            }
            return targets;
        }

        void solveContactVelocity(Contact &contact, const PreparedContact &prepared, float restitutionTarget,
                                  bool response) {
            RigidBody &a = *contact.a;
            RigidBody &b = *contact.b;
            const glm::vec3 offsetA = prepared.offsetA;
            const glm::vec3 offsetB = prepared.offsetB;
            glm::vec3 relative = velocityAtOffset(b, offsetB) - velocityAtOffset(a, offsetA);

            const float normalMass = prepared.normalMass;
            if (normalMass <= 1e-12f)
                return;
            const float change = (restitutionTarget - glm::dot(relative, contact.normal)) / normalMass;
            const float previousNormal = contact.normalImpulse;
            contact.normalImpulse = std::max(0.0f, previousNormal + change);
            const float normalChange = contact.normalImpulse - previousNormal;
            if (a.mode == BodyMode::Dynamic) {
                a.linearVelocity -= contact.normal * (normalChange * a.inverseMass);
                a.angularVelocity -= prepared.normalAngularA * normalChange;
            }
            if (b.mode == BodyMode::Dynamic) {
                b.linearVelocity += contact.normal * (normalChange * b.inverseMass);
                b.angularVelocity += prepared.normalAngularB * normalChange;
            }
            if (contact.friction == 0.0f) return;

            if (response) {
                // The normal impulse moved the contact's relative velocity by K n dlambda.
                relative += prepared.normalResponse * normalChange;
                ++experimentCounters().responseFrictionSolves;
            } else {
                relative = velocityAtOffset(b, offsetB) - velocityAtOffset(a, offsetA);
            }
            const glm::vec3 tangent = relative - contact.normal * glm::dot(relative, contact.normal);
            const float tangentSpeedSquared = glm::dot(tangent, tangent);
            if (tangentSpeedSquared <= 1e-12f)
                return;
            // Use the unnormalized tangent in the quadratic mass expression;
            // the factors of its length cancel, avoiding a square root per row.
            const float tangentMass = inverseEffectiveMass(prepared, tangent);
            if (tangentMass <= 1e-12f * tangentSpeedSquared)
                return;

            const glm::vec3 previousFriction = contact.frictionImpulse;
            contact.frictionImpulse -= tangent * (tangentSpeedSquared / tangentMass);
            const float frictionLimit = contact.friction * contact.normalImpulse;
            const float magnitudeSquared = glm::dot(contact.frictionImpulse, contact.frictionImpulse);
            if (magnitudeSquared > frictionLimit * frictionLimit)
                contact.frictionImpulse *= frictionLimit / std::sqrt(magnitudeSquared);
            applyContactImpulse(a, b, prepared, contact.frictionImpulse - previousFriction);
        }

        // Dense union-find over the solver's body list (RigidBody::solverIndex).
        class BodySets {
        public:
            explicit BodySets(std::size_t count) : parent_(count) {
                for (std::size_t index = 0; index < count; ++index) parent_[index] = static_cast<std::uint32_t>(index);
            }
            std::uint32_t root(std::uint32_t at) {
                while (parent_[at] != at) at = parent_[at] = parent_[parent_[at]];
                return at;
            }
            void join(const RigidBody *a, const RigidBody *b) {
                const auto first = root(a->solverIndex), second = root(b->solverIndex);
                if (first != second) parent_[second] = first;
            }
        private:
            std::vector<std::uint32_t> parent_;
        };

        std::vector<std::vector<std::size_t>> contactIslands(std::size_t bodyCount, const std::vector<Contact> &contactsFound) {
            BodySets sets{bodyCount};
            for (const Contact &contact : contactsFound)
                if (contact.a->mode == BodyMode::Dynamic && contact.b->mode == BodyMode::Dynamic) sets.join(contact.a, contact.b);
            std::vector<std::vector<std::size_t>> islands;
            constexpr std::uint32_t none = ~std::uint32_t{0};
            std::vector<std::uint32_t> islandForRoot(bodyCount, none);
            for (std::size_t index = 0; index < contactsFound.size(); ++index) {
                const Contact &contact = contactsFound[index];
                const RigidBody *dynamicBody = contact.a->mode == BodyMode::Dynamic ? contact.a : contact.b;
                std::uint32_t &slot = islandForRoot[sets.root(dynamicBody->solverIndex)];
                if (slot == none) {
                    slot = static_cast<std::uint32_t>(islands.size());
                    islands.emplace_back();
                }
                islands[slot].push_back(index);
            }
            std::stable_sort(islands.begin(), islands.end(), [](const auto &left, const auto &right) {
                return left.size() > right.size();
            });
            return islands;
        }

        // Islands for the velocity solve with joints: dynamic bodies joined by a
        // contact or a constraint share one. Each island keeps the serial order
        // of its contacts and constraints, and islands share no dynamic body, so
        // solving them on separate workers gives exactly the serial result.
        // A joint to a static or kinematic body belongs to its dynamic end; the
        // other end is only read. One between two such bodies moves nothing: it
        // goes with the first island, only so that it is prepared.
        struct SolverIsland {
            std::vector<std::size_t> contacts;
            std::vector<SolverConstraint *> constraints;
        };

        std::vector<SolverIsland> solverIslands(std::size_t bodyCount, const std::vector<Contact> &contactsFound,
                                                const std::vector<SolverConstraint *> &constraints) {
            BodySets sets{bodyCount};
            for (const SolverConstraint *constraint : constraints)
                if (constraint->a->mode == BodyMode::Dynamic && constraint->b->mode == BodyMode::Dynamic)
                    sets.join(constraint->a, constraint->b);
            for (const Contact &contact : contactsFound)
                if (contact.a->mode == BodyMode::Dynamic && contact.b->mode == BodyMode::Dynamic) sets.join(contact.a, contact.b);
            std::vector<SolverIsland> islands;
            constexpr std::uint32_t none = ~std::uint32_t{0};
            std::vector<std::uint32_t> islandForRoot(bodyCount, none);
            const auto islandOf = [&](const RigidBody *body) -> SolverIsland & {
                std::uint32_t &slot = islandForRoot[sets.root(body->solverIndex)];
                if (slot == none) {
                    slot = static_cast<std::uint32_t>(islands.size());
                    islands.emplace_back();
                }
                return islands[slot];
            };
            for (std::size_t at = 0; at < contactsFound.size(); ++at) {
                const Contact &contact = contactsFound[at];
                islandOf(contact.a->mode == BodyMode::Dynamic ? contact.a : contact.b).contacts.push_back(at);
            }
            std::vector<SolverConstraint *> unmoving;
            for (SolverConstraint *constraint : constraints) {
                const RigidBody *moving = constraint->a->mode == BodyMode::Dynamic ? constraint->a
                                        : constraint->b->mode == BodyMode::Dynamic ? constraint->b : nullptr;
                if (moving) islandOf(moving).constraints.push_back(constraint);
                else unmoving.push_back(constraint);
            }
            if (islands.empty()) return islands;
            islands.front().constraints.insert(islands.front().constraints.end(), unmoving.begin(), unmoving.end());
            // Largest first, so the biggest island starts at once and the small
            // ones fill in around it. Each island is solved whole by one thread,
            // so the order changes nothing in the result.
            std::stable_sort(islands.begin(), islands.end(), [](const SolverIsland &left, const SolverIsland &right) {
                return left.contacts.size() + 4 * left.constraints.size() > right.contacts.size() + 4 * right.constraints.size();
            });
            return islands;
        }

        void correctPositions(const std::vector<Contact> &contactsFound) {
            // Keep correction separate from velocities so it does not inject energy.
            // Divide the correction between all contact points for the body pair.
            // Contacts for each body pair are contiguous in broadphase candidate order.
            for (std::size_t first = 0; first < contactsFound.size();) {
                std::size_t end = first + 1;
                while (end < contactsFound.size() && contactsFound[end].a == contactsFound[first].a &&
                       contactsFound[end].b == contactsFound[first].b)
                    ++end;
                const float inverseMassSum = contactsFound[first].a->inverseMass + contactsFound[first].b->inverseMass;
                if (inverseMassSum > 0.0f) {
                    const float divisor = inverseMassSum * static_cast<float>(end - first);
                    for (std::size_t index = first; index < end; ++index) {
                        const Contact &contact = contactsFound[index];
                        const float correction = 0.35f * std::max(contact.penetration - 0.002f, 0.0f) / divisor;
                        if (correction == 0.0f) continue;  // adds a signed zero at most
                        contact.a->worldPose.position -= contact.normal * correction * contact.a->inverseMass;
                        contact.b->worldPose.position += contact.normal * correction * contact.b->inverseMass;
                    }
                }
                first = end;
            }
        }

        // Moves a body in the plane across `normal`: turns it about `pivot`
        // around the normal, then translates it.
        void slideBody(RigidBody &body, glm::vec3 pivot, glm::vec3 normal, float angle, glm::vec3 shift) {
            const glm::quat turn = glm::angleAxis(angle, normal);
            body.worldPose.position = pivot + turn * (body.worldPose.position - pivot) + shift;
            body.worldPose.rotation = glm::normalize(turn * body.worldPose.rotation);
        }

        // Static friction. Damping the contact velocity alone cannot hold a body
        // still: whatever the solve leaves unconverged, and every push applied
        // before it, moves the body a little each substep. So a pair that
        // friction is holding remembers where it touched, and is put back there
        // until it asks for more than friction can give, lifts, or is moved.
        void holdGrips(const std::vector<SolverBody> &bodies, const std::vector<Contact> &contactsFound) {
            constexpr float lifted = 1e-4f;
            constexpr float torn = 5e-3f;
            constexpr float spacing = 1e-2f;
            constexpr unsigned patience = 24;
            for (const SolverBody &entry : bodies)
                for (Grip &grip : entry.body->grips) ++grip.idle;

            for (std::size_t first = 0, end = 0; first < contactsFound.size(); first = end) {
                const Contact &head = contactsFound[first];
                bool loaded = false, holding = false;
                for (end = first; end < contactsFound.size(); ++end) {
                    const Contact &contact = contactsFound[end];
                    if (contact.a != head.a || contact.b != head.b || contact.colliderA != head.colliderA ||
                        contact.colliderB != head.colliderB) break;
                    if (contact.friction == 0.0f || contact.normalImpulse <= 0.0f) continue;
                    loaded = true;
                    const float limit = 0.999f * contact.friction * contact.normalImpulse;
                    if (glm::length2(contact.frictionImpulse) < limit * limit) holding = true;
                }
                if (!loaded) continue;
                // The dynamic body keeps the record.
                const bool swapped = head.a->mode != BodyMode::Dynamic;
                RigidBody &self = swapped ? *head.b : *head.a;
                RigidBody &other = swapped ? *head.a : *head.b;
                if (self.mode != BodyMode::Dynamic) continue;
                const std::size_t collider = swapped ? head.colliderB : head.colliderA;
                const std::size_t otherCollider = swapped ? head.colliderA : head.colliderB;
                auto found = std::find_if(self.grips.begin(), self.grips.end(), [&](const Grip &grip) {
                    return grip.other == &other && grip.collider == collider && grip.otherCollider == otherCollider;
                });
                if (!holding) {
                    if (found != self.grips.end()) self.grips.erase(found);
                    continue;
                }
                if (found == self.grips.end()) {
                    self.grips.push_back({&other, collider, otherCollider});
                    found = self.grips.end() - 1;
                }
                Grip &grip = *found;
                grip.idle = 0;
                // Toward self from the surface it rests on.
                const glm::vec3 normal = swapped ? head.normal : -head.normal;
                const auto flatten = [normal](glm::vec3 v) { return v - normal * glm::dot(v, normal); };

                glm::vec3 now[4], held[4];
                unsigned kept = 0;
                for (unsigned i = 0; i < grip.count; ++i) {
                    const glm::vec3 mine = self.worldPose.transformPoint(grip.local[i]);
                    const glm::vec3 theirs = other.worldPose.transformPoint(grip.otherLocal[i]);
                    if (glm::dot(mine - theirs, normal) > lifted ||
                        glm::length2(flatten(mine - theirs)) > torn * torn) continue;
                    grip.local[kept] = grip.local[i];
                    grip.otherLocal[kept] = grip.otherLocal[i];
                    now[kept] = mine;
                    held[kept] = theirs;
                    ++kept;
                }
                grip.count = kept;

                if (kept != 0) {
                    glm::vec3 from{0.0f}, to{0.0f};
                    for (unsigned i = 0; i < kept; ++i) { from += now[i]; to += held[i]; }
                    from /= static_cast<float>(kept);
                    to /= static_cast<float>(kept);
                    float along = 0.0f, across = 0.0f;
                    for (unsigned i = 0; i < kept; ++i) {
                        const glm::vec3 r = flatten(now[i] - from), s = flatten(held[i] - to);
                        along += glm::dot(r, s);
                        across += glm::dot(normal, glm::cross(r, s));
                    }
                    const float angle = kept > 1 ? std::atan2(across, along) : 0.0f;
                    const glm::vec3 shift = flatten(to - from);
                    // Two dynamic bodies share the correction by mobility.
                    const float share = other.mode == BodyMode::Dynamic
                        ? self.inverseMass / (self.inverseMass + other.inverseMass) : 1.0f;
                    slideBody(self, from, normal, angle * share, shift * share);
                    if (share < 1.0f) slideBody(other, to, normal, angle * (share - 1.0f), shift * (share - 1.0f));
                }

                // Take hold of any new spot that is apart from those already held.
                for (std::size_t at = first; at < end && grip.count < 4; ++at) {
                    const glm::vec3 point = contactsFound[at].point;
                    bool near = false;
                    for (unsigned i = 0; i < grip.count; ++i)
                        near = near || glm::length2(self.worldPose.transformPoint(grip.local[i]) - point) < spacing * spacing;
                    if (near) continue;
                    grip.local[grip.count] = self.worldPose.inverse().transformPoint(point);
                    grip.otherLocal[grip.count] = other.worldPose.inverse().transformPoint(point);
                    ++grip.count;
                }
            }

            // A pair that has stayed apart has let go.
            for (const SolverBody &entry : bodies)
                std::erase_if(entry.body->grips, [](const Grip &grip) { return grip.idle > patience; });
        }
    }

    void WakeFrontier::clear() {
        links_.clear();
        frontier_.clear();
    }

    bool WakeFrontier::active(const RigidBody &body) {
        return (body.mode == BodyMode::Dynamic && !body.sleeping) ||
               (body.mode == BodyMode::Kinematic &&
                (glm::length2(body.linearVelocity) > 0.0f || glm::length2(body.angularVelocity) > 0.0f));
    }

    void WakeFrontier::wake(RigidBody &body) {
        if (!body.sleeping) return;
        body.sleeping = false;
        body.sleepTime = 0.0f;
        frontier_.push_back(&body);
    }

    void WakeFrontier::add(RigidBody &a, RigidBody &b) {
        if (active(a)) wake(b);
        else if (active(b)) wake(a);
        else if (a.sleeping && b.sleeping) links_.emplace_back(&a, &b);
    }

    void WakeFrontier::spread() {
        // Links are only worth indexing once something woke; a dormant world stops here.
        if (frontier_.empty() || links_.empty()) return;
        const std::size_t count = links_.size();
        links_.reserve(count * 2);
        for (std::size_t at = 0; at < count; ++at) links_.emplace_back(links_[at].second, links_[at].first);
        std::sort(links_.begin(), links_.end(), [](const auto &left, const auto &right) { return before(left, right.first); });
        for (std::size_t at = 0; at < frontier_.size(); ++at) {
            const RigidBody *body = frontier_[at];
            for (auto link = std::lower_bound(links_.begin(), links_.end(), body, before);
                 link != links_.end() && link->first == body; ++link)
                wake(*link->second);
        }
    }

    void updateSleeping(const std::vector<SolverBody> &bodies, const ContactCache &contacts,
                        const std::vector<SolverConstraint *> &constraints,
                        glm::vec3 gravity, float deltaTime) {
        // Sleep connected dynamics together: an independently sleeping box must
        // never become a fixed support for another member of its stack.
        // The last substep already assigned dense indices to all bodies.
        BodySets sets{bodies.size()};
        for (const Contact &contact : contacts) {
            if (contact.a->mode == BodyMode::Dynamic && contact.b->mode == BodyMode::Dynamic) {
                sets.join(contact.a, contact.b);
            }
        }
        for (const SolverConstraint *joint : constraints) {
            if (joint->broken) continue;
            if (joint->a->mode == BodyMode::Dynamic && joint->b->mode == BodyMode::Dynamic) {
                sets.join(joint->a, joint->b);
            }
        }
        std::vector<bool> supported(bodies.size(), glm::length2(gravity) < 1e-12f);
        std::vector<bool> ready(bodies.size(), true);
        for (const SolverConstraint *joint : constraints) {
            if (joint->broken) continue;
            if (joint->a->mode == BodyMode::Dynamic && joint->b->mode != BodyMode::Dynamic)
                supported[sets.root(joint->a->solverIndex)] = true;
            if (joint->b->mode == BodyMode::Dynamic && joint->a->mode != BodyMode::Dynamic)
                supported[sets.root(joint->b->solverIndex)] = true;
        }
        for (const Contact &contact : contacts) {
            // A wall is not support against gravity; do not freeze a falling body.
            if (contact.a->mode == BodyMode::Dynamic && contact.b->mode != BodyMode::Dynamic &&
                glm::dot(contact.normal, gravity) > 0.2f * glm::length(gravity))
                supported[sets.root(contact.a->solverIndex)] = true;
            if (contact.b->mode == BodyMode::Dynamic && contact.a->mode != BodyMode::Dynamic &&
                glm::dot(contact.normal, gravity) < -0.2f * glm::length(gravity))
                supported[sets.root(contact.b->solverIndex)] = true;
        }
        for (std::size_t i = 0; i < bodies.size(); ++i) {
            RigidBody &body = *bodies[i].body;
            if (body.mode != BodyMode::Dynamic) continue;
            if (body.sleeping) continue;
            constexpr float linearThreshold = 0.05f;
            constexpr float angularThreshold = 0.05f;
            if (glm::length2(body.linearVelocity) < linearThreshold * linearThreshold &&
                glm::length2(body.angularVelocity) < angularThreshold * angularThreshold &&
                glm::length2(body.force) < 1e-12f && glm::length2(body.torque) < 1e-12f)
                body.sleepTime += deltaTime;
            else
                body.sleepTime = 0.0f;
            if (body.sleepTime < 0.5f) ready[sets.root(body.solverIndex)] = false;
        }
        for (std::size_t i = 0; i < bodies.size(); ++i) {
            RigidBody &body = *bodies[i].body;
            if (body.mode != BodyMode::Dynamic) continue;
            if (ready[sets.root(body.solverIndex)] && supported[sets.root(body.solverIndex)]) {
                body.sleeping = true;
                body.linearVelocity = glm::vec3{0.0f};
                body.angularVelocity = glm::vec3{0.0f};
            }
        }
    }

    void simulateSubstep(std::vector<SolverBody> &bodies, glm::vec3 gravity,
                         float deltaTime, unsigned iterations, ContactCache &cache,
                         SolverDiagnostics &diagnostics, std::vector<SolverConstraint *> &constraints,
                         Workers &workers, bool useSimd, SubstepCache &scratch) {
        const bool hasCcd = std::any_of(bodies.begin(), bodies.end(), [](const SolverBody &entry) {
            return entry.body->mode == BodyMode::Dynamic && !entry.body->sleeping && entry.body->continuousCollision;
        });
        if (scratch.byBody.empty())
            for (std::size_t index = 0; index < bodies.size(); ++index)
                bodies[index].body->solverIndex = static_cast<std::uint32_t>(index);
        std::vector<PFrame> previousPoses;
        if (hasCcd) previousPoses.reserve(bodies.size());
        for (const SolverBody &entry : bodies) {
            if (hasCcd) previousPoses.push_back(entry.body->worldPose);
            integrateBody(*entry.body, gravity, deltaTime);
        }
        const SuppressedPairs suppressed{scratch, constraints};
        if (hasCcd) preventStaticTunneling(bodies, previousPoses, suppressed);

        const auto collisionStart = std::chrono::steady_clock::now();
        const CacheIndex cacheIndex{cache};
        std::vector<Contact> contactsFound = findContacts(bodies, diagnostics, suppressed, workers, useSimd, cacheIndex, scratch);
        const auto solveStart = std::chrono::steady_clock::now();
        diagnostics.collisionMilliseconds += std::chrono::duration<double, std::milli>(solveStart - collisionStart).count();
        diagnostics.contactPoints += contactsFound.size();
        for (const Contact &contact : contactsFound)
            diagnostics.maxPenetration = std::max(diagnostics.maxPenetration, contact.penetration);
        // A contact with an awake body transfers activity through the whole stack, and a
        // contact that was not there before wakes whoever sleeps on either side of it.
        scratch.wakes.clear();
        for (const Contact &contact : contactsFound) {
            if (!contact.a->sleeping && !contact.b->sleeping)
                continue;
            if (!WakeFrontier::active(*contact.a) && !WakeFrontier::active(*contact.b)) {
                bool known = false;
                cacheIndex.forPair(contact.a, contact.b, [&](const Contact &old) {
                    known = known || (old.colliderA == contact.colliderA && old.colliderB == contact.colliderB);
                });
                if (!known) {
                    scratch.wakes.wake(*contact.a);
                    scratch.wakes.wake(*contact.b);
                }
            }
            scratch.wakes.link(*contact.a, *contact.b);
        }
        scratch.wakes.spread();
        // Keep dormant contacts for island bookkeeping and event-independent wakeup,
        // but do not prepare or solve them until a connected body becomes active.
        std::vector<Contact> dormant;
        auto activeEnd = std::stable_partition(contactsFound.begin(), contactsFound.end(), [](const Contact &contact) {
            return (contact.a->mode == BodyMode::Dynamic && !contact.a->sleeping) ||
                   (contact.b->mode == BodyMode::Dynamic && !contact.b->sleeping);
        });
        dormant.assign(activeEnd, contactsFound.end());
        contactsFound.erase(activeEnd, contactsFound.end());
        scratch.massFrames.resize(bodies.size());
        scratch.massFrameReady.assign(bodies.size(), 0);
        if (scratch.movingBounds.size() >= kParallelBodies)
            workers.parallelFor(scratch.movingBounds.size(), [&](const std::size_t begin, const std::size_t end) {
                for (std::size_t moving = begin; moving < end; ++moving) {
                    const RigidBody &body = *bodies[scratch.movingBounds[moving].first].body;
                    if (!body.sleeping) massFrame(body, scratch);
                }
            });
        const std::vector<PreparedContact> prepared = prepareContacts(contactsFound, scratch, workers);
        const bool response = scratch.options.contactResponse;
        const std::vector<float> targets = restitutionTargets(contactsFound, prepared);
        if (!contactsFound.empty()) warmStart(contactsFound, cache, cacheIndex, prepared);
        for (SolverConstraint *constraint : constraints) {
            constraint->linearImpulse = glm::vec3{0.0f};
            constraint->angularImpulse = glm::vec3{0.0f};
            constraint->limitImpulse = 0.0f;
            constraint->swingImpulse = 0.0f;
            constraint->motorImpulse = 0.0f;
            constraint->forceApplied = false;
            constraint->drivesSolved = 0;
            // Pre-fill shared endpoints on the calling thread before any island jobs.
            massFrame(*constraint->a, scratch);
            massFrame(*constraint->b, scratch);
        }
        // Preserve first-iteration ordering, including one-shot motor
        // and spring impulses. Only joints with rows need later iterations.
        const auto solveGroup = [&](const std::vector<SolverConstraint *> &group,
                                    const std::vector<std::size_t> *indices) {
            std::vector<SolverConstraint *> iterative;
            iterative.reserve(group.size());
            const auto &frames = std::as_const(scratch.massFrames);
            for (SolverConstraint *joint : group) {
                const auto &a = frames[joint->a->solverIndex];
                const auto &b = frames[joint->b->solverIndex];
                prepareConstraint(*joint, deltaTime, a.inertia, b.inertia, a.center, b.center);
                if (joint->rowCount != 0) iterative.push_back(joint);
            }
            for (unsigned iteration = 0; iteration < iterations; ++iteration) {
                if (indices) {
                    for (const std::size_t index : *indices)
                        solveContactVelocity(contactsFound[index], prepared[index], targets[index], response);
                } else {
                    for (std::size_t index = 0; index < contactsFound.size(); ++index)
                        solveContactVelocity(contactsFound[index], prepared[index], targets[index], response);
                }
                for (SolverConstraint *constraint : iteration == 0 ? group : iterative)
                    solveConstraint(*constraint, deltaTime);
            }
        };
        // Separate islands have no shared dynamic bodies. Static/kinematic
        // bodies are read-only in the velocity solver and can be shared safely.
        if (workers.count() > 1 && constraints.empty() && contactsFound.size() >= 32) {
            const auto islands = contactIslands(bodies.size(), contactsFound);
            if (islands.size() > 1) {
                workers.parallelFor(islands.size(), [&](std::size_t begin, std::size_t end) {
                    for (std::size_t island = begin; island < end; ++island)
                        for (unsigned iteration = 0; iteration < iterations; ++iteration)
                            for (const std::size_t index : islands[island])
                                solveContactVelocity(contactsFound[index], prepared[index], targets[index], response);
                });
            } else {
                for (unsigned iteration = 0; iteration < iterations; ++iteration)
                    for (std::size_t index = 0; index < contactsFound.size(); ++index)
                        solveContactVelocity(contactsFound[index], prepared[index], targets[index], response);
            }
        } else {
            // Ragdolls: each figure (with whatever it is touching) is an island.
            const auto islands = workers.count() > 1 && !constraints.empty()
                ? solverIslands(bodies.size(), contactsFound, constraints) : std::vector<SolverIsland>{};
            diagnostics.islands = std::max(diagnostics.islands, islands.size());
            if (islands.size() > 1) {
                workers.parallelFor(islands.size(), [&](std::size_t begin, std::size_t end) {
                    for (std::size_t island = begin; island < end; ++island) {
                        const SolverIsland &group = islands[island];
                        solveGroup(group.constraints, &group.contacts);
                    }
                });
            } else {
                solveGroup(constraints, nullptr);
            }
        }
        correctPositions(contactsFound);
        holdGrips(bodies, contactsFound);
        contactsFound.insert(contactsFound.end(), dormant.begin(), dormant.end());
        cache = std::move(contactsFound);
        diagnostics.solverMilliseconds += std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - solveStart).count();
    }
}
