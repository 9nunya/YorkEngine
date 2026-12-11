#include "engine/physics/detail/solver.hxx"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <utility>
#include <unordered_map>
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

        std::vector<PreparedContact> prepareContacts(const std::vector<Contact> &contactsFound) {
            std::vector<PreparedContact> prepared;
            prepared.reserve(contactsFound.size());
            for (const Contact &contact : contactsFound) {
                PreparedContact item{};
                item.offsetA = contact.point - worldCenterOfMass(*contact.a);
                item.offsetB = contact.point - worldCenterOfMass(*contact.b);
                const glm::mat3 crossA = crossMatrix(item.offsetA);
                const glm::mat3 crossB = crossMatrix(item.offsetB);
                item.angularImpulseA = worldInverseInertia(*contact.a) * crossA;
                item.angularImpulseB = worldInverseInertia(*contact.b) * crossB;
                // K maps an impulse to the resulting relative point velocity.
                item.effectiveMass = glm::mat3{contact.a->inverseMass + contact.b->inverseMass} -
                                     crossA * item.angularImpulseA - crossB * item.angularImpulseB;
                item.normalMass = inverseEffectiveMass(item, contact.normal);
                item.normalAngularA = item.angularImpulseA * contact.normal;
                item.normalAngularB = item.angularImpulseB * contact.normal;
                prepared.push_back(item);
            }
            return prepared;
        }

        void integrateBody(RigidBody &body, glm::vec3 gravity, float deltaTime) {
            if (body.mode == BodyMode::Static || body.sleeping)
                return;

            if (body.mode == BodyMode::Dynamic) {
                body.linearVelocity += (gravity + body.force * body.inverseMass) * deltaTime;
                body.angularVelocity += worldInverseInertia(body) * body.torque * deltaTime;
                body.linearVelocity /= 1.0f + body.linearDamping * deltaTime;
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

        BodyPair orderedPair(const RigidBody *a, const RigidBody *b) {
            return std::less<const RigidBody *>{}(a, b) ? BodyPair{a, b} : BodyPair{b, a};
        }

        // Body pairs joined by an intact constraint that does not collide its
        // bodies, sorted for lookup: a scan of every constraint per candidate
        // pair made collision filtering quadratic in joints.
        class SuppressedPairs {
        public:
            explicit SuppressedPairs(const std::vector<SolverConstraint *> &constraints) {
                pairs_.reserve(constraints.size());
                for (const SolverConstraint *joint : constraints)
                    if (!joint->broken && !joint->collideConnected) pairs_.push_back(orderedPair(joint->a, joint->b));
                std::sort(pairs_.begin(), pairs_.end(), std::less<>{});
            }
            [[nodiscard]] bool contains(const RigidBody *a, const RigidBody *b) const {
                return std::binary_search(pairs_.begin(), pairs_.end(), orderedPair(a, b), std::less<>{});
            }
        private:
            std::vector<BodyPair> pairs_;
        };

        // The previous substep's contacts grouped by body pair (each group in
        // cache order), so per-pair lookups need not scan the whole cache.
        class CacheIndex {
        public:
            explicit CacheIndex(const ContactCache &cache) : cache_{cache} {
                order_.resize(cache.size());
                for (std::size_t index = 0; index < cache.size(); ++index) order_[index] = index;
                std::stable_sort(order_.begin(), order_.end(), [&cache](std::size_t left, std::size_t right) {
                    return key(cache[left]) < key(cache[right]);
                });
            }
            // Calls visit(contact) for each cached contact between a and b, in cache order.
            template <typename Visit>
            void forPair(const RigidBody *a, const RigidBody *b, Visit &&visit) const {
                const BodyPair wanted{a, b};
                auto at = std::lower_bound(order_.begin(), order_.end(), wanted, [this](std::size_t index, const BodyPair &pair) {
                    return key(cache_[index]) < pair;
                });
                for (; at != order_.end() && key(cache_[*at]) == wanted; ++at) visit(cache_[*at]);
            }
        private:
            static BodyPair key(const Contact &contact) { return {contact.a, contact.b}; }
            const ContactCache &cache_;
            std::vector<std::size_t> order_;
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
                                          bool useSimd, const CacheIndex &cache) {
            std::vector<RigidBody *> pointers;
            pointers.reserve(bodies.size());
            for (const SolverBody &body : bodies)
                pointers.push_back(body.body);
            // Static-static pairs carry no impulse, so the solver never sees them.
            const auto candidates = candidatePairs(pointers, useSimd, false);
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
                    contacts(*bodies[first].body, *bodies[second].body, output);
            };
            std::vector<Contact> result;
            // Small scenes are cheaper without thread scheduling and per-pair buffers.
            if (workers.count() == 1 || candidates.size() < 32) {
                for (std::size_t index = 0; index < candidates.size(); ++index)
                    processPair(index, result);
            } else {
                std::vector<std::vector<Contact>> perPair(candidates.size());
                workers.parallelFor(candidates.size(), [&](std::size_t begin, std::size_t end) {
                    for (std::size_t index = begin; index < end; ++index)
                        processPair(index, perPair[index]);
                });
                for (auto &pair : perPair)
                    result.insert(result.end(), pair.begin(), pair.end());
            }
            return result;
        }

        struct ContactPair {
            const RigidBody *a;
            const RigidBody *b;
            std::size_t colliderA;
            std::size_t colliderB;

            bool operator==(const ContactPair &) const = default;
        };

        struct ContactPairHash {
            std::size_t operator()(const ContactPair &key) const noexcept {
                std::size_t result = std::hash<const RigidBody *>{}(key.a);
                const auto combine = [&result](std::size_t value) {
                    result ^= value + 0x9e3779b9 + (result << 6) + (result >> 2);
                };
                combine(std::hash<const RigidBody *>{}(key.b));
                combine(key.colliderA);
                combine(key.colliderB);
                return result;
            }
        };

        ContactPair contactPair(const Contact &contact) {
            return {contact.a, contact.b, contact.colliderA, contact.colliderB};
        }

        void warmStart(std::vector<Contact> &contactsFound, const ContactCache &cache,
                       const std::vector<PreparedContact> &prepared) {
            // One hash entry per collider pair; contact indices form an inline
            // chain. Avoid one heap-allocated hash node per manifold point.
            std::unordered_map<ContactPair, std::size_t, ContactPairHash> previousByPair;
            previousByPair.reserve(cache.size() / 4 + 1);
            std::vector<std::size_t> next(cache.size(), cache.size());
            for (std::size_t index = 0; index < cache.size(); ++index) {
                const auto [pair, inserted] = previousByPair.try_emplace(contactPair(cache[index]), index);
                if (!inserted) {
                    next[index] = pair->second;
                    pair->second = index;
                }
            }
            std::vector<bool> used(cache.size(), false);
            for (std::size_t contactIndex = 0; contactIndex < contactsFound.size(); ++contactIndex) {
                Contact &contact = contactsFound[contactIndex];
                contact.localPointA = contact.a->worldPose.inverse().transformPoint(contact.point);
                contact.localPointB = contact.b->worldPose.inverse().transformPoint(contact.point);
                float bestDistance = 0.02f * 0.02f * 2.0f;
                std::size_t best = cache.size();
                const auto pair = previousByPair.find(contactPair(contact));
                if (pair == previousByPair.end()) continue;
                for (std::size_t index = pair->second; index != cache.size(); index = next[index]) {
                    const Contact &previous = cache[index];
                    if (used[index] || glm::dot(previous.normal, contact.normal) < 0.95f)
                        continue;
                    const float distance = glm::length2(previous.localPointA - contact.localPointA) +
                                           glm::length2(previous.localPointB - contact.localPointB);
                    if (distance < bestDistance) {
                        bestDistance = distance;
                        best = index;
                    }
                }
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

        std::vector<float> restitutionTargets(const std::vector<Contact> &contactsFound) {
            std::vector<float> targets;
            targets.reserve(contactsFound.size());
            for (const Contact &contact : contactsFound) {
                const glm::vec3 offsetA = contact.point - worldCenterOfMass(*contact.a);
                const glm::vec3 offsetB = contact.point - worldCenterOfMass(*contact.b);
                const glm::vec3 relative = velocityAtOffset(*contact.b, offsetB) -
                                           velocityAtOffset(*contact.a, offsetA);
                const float normalVelocity = glm::dot(relative, contact.normal);
                targets.push_back(normalVelocity < -1.0f ? -contact.restitution * normalVelocity : 0.0f);
            }
            return targets;
        }

        void solveContactVelocity(Contact &contact, const PreparedContact &prepared, float restitutionTarget) {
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

            relative = velocityAtOffset(b, offsetB) - velocityAtOffset(a, offsetA);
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
        // Empty when that cannot be guaranteed (a constraint touching a static or
        // kinematic body, which more than one island could reach).
        struct SolverIsland {
            std::vector<std::size_t> contacts;
            std::vector<SolverConstraint *> constraints;
        };

        std::vector<SolverIsland> solverIslands(std::size_t bodyCount, const std::vector<Contact> &contactsFound,
                                                const std::vector<SolverConstraint *> &constraints) {
            for (const SolverConstraint *constraint : constraints)
                if (constraint->a->mode != BodyMode::Dynamic || constraint->b->mode != BodyMode::Dynamic) return {};
            BodySets sets{bodyCount};
            for (const SolverConstraint *constraint : constraints) sets.join(constraint->a, constraint->b);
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
            for (SolverConstraint *constraint : constraints) islandOf(constraint->a).constraints.push_back(constraint);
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
                        contact.a->worldPose.position -= contact.normal * correction * contact.a->inverseMass;
                        contact.b->worldPose.position += contact.normal * correction * contact.b->inverseMass;
                    }
                }
                first = end;
            }
        }
    }

    void updateSleeping(const std::vector<SolverBody> &bodies, const ContactCache &contacts,
                        const std::vector<SolverConstraint *> &constraints,
                        glm::vec3 gravity, float deltaTime) {
        // Sleep connected dynamics together: an independently sleeping box must
        // never become a fixed support for another member of its stack.
        std::unordered_map<RigidBody *, std::size_t> indices;
        std::vector<RigidBody *> dynamicBodies;
        for (const SolverBody &entry : bodies) {
            if (entry.body->mode == BodyMode::Dynamic) {
                indices.emplace(entry.body, dynamicBodies.size());
                dynamicBodies.push_back(entry.body);
            }
        }
        std::vector<std::size_t> parent(dynamicBodies.size());
        for (std::size_t i = 0; i < parent.size(); ++i) parent[i] = i;
        const auto root = [&](std::size_t index) {
            while (parent[index] != index) index = parent[index];
            return index;
        };
        for (const Contact &contact : contacts) {
            if (contact.a->mode == BodyMode::Dynamic && contact.b->mode == BodyMode::Dynamic) {
                const auto a = root(indices.at(contact.a)), b = root(indices.at(contact.b));
                if (a != b) parent[b] = a;
            }
        }
        for (const SolverConstraint *joint : constraints) {
            if (joint->broken) continue;
            if (joint->a->mode == BodyMode::Dynamic && joint->b->mode == BodyMode::Dynamic) {
                const auto a = root(indices.at(joint->a)), b = root(indices.at(joint->b));
                if (a != b) parent[b] = a;
            }
        }
        std::vector<bool> supported(dynamicBodies.size(), glm::length2(gravity) < 1e-12f);
        std::vector<bool> ready(dynamicBodies.size(), true);
        for (const SolverConstraint *joint : constraints) {
            if (joint->broken) continue;
            if (joint->a->mode == BodyMode::Dynamic && joint->b->mode != BodyMode::Dynamic)
                supported[root(indices.at(joint->a))] = true;
            if (joint->b->mode == BodyMode::Dynamic && joint->a->mode != BodyMode::Dynamic)
                supported[root(indices.at(joint->b))] = true;
        }
        for (const Contact &contact : contacts) {
            // A wall is not support against gravity; do not freeze a falling body.
            if (contact.a->mode == BodyMode::Dynamic && contact.b->mode != BodyMode::Dynamic &&
                glm::dot(contact.normal, gravity) > 0.2f * glm::length(gravity))
                supported[root(indices.at(contact.a))] = true;
            if (contact.b->mode == BodyMode::Dynamic && contact.a->mode != BodyMode::Dynamic &&
                glm::dot(contact.normal, gravity) < -0.2f * glm::length(gravity))
                supported[root(indices.at(contact.b))] = true;
        }
        for (std::size_t i = 0; i < dynamicBodies.size(); ++i) {
            RigidBody &body = *dynamicBodies[i];
            if (body.sleeping) continue;
            constexpr float linearThreshold = 0.05f;
            constexpr float angularThreshold = 0.05f;
            if (glm::length2(body.linearVelocity) < linearThreshold * linearThreshold &&
                glm::length2(body.angularVelocity) < angularThreshold * angularThreshold &&
                glm::length2(body.force) < 1e-12f && glm::length2(body.torque) < 1e-12f)
                body.sleepTime += deltaTime;
            else
                body.sleepTime = 0.0f;
            if (body.sleepTime < 0.5f) ready[root(i)] = false;
        }
        for (std::size_t i = 0; i < dynamicBodies.size(); ++i) {
            RigidBody &body = *dynamicBodies[i];
            if (ready[root(i)] && supported[root(i)]) {
                body.sleeping = true;
                body.linearVelocity = glm::vec3{0.0f};
                body.angularVelocity = glm::vec3{0.0f};
            }
        }
    }

    void simulateSubstep(std::vector<SolverBody> &bodies, glm::vec3 gravity,
                         float deltaTime, unsigned iterations, ContactCache &cache,
                         SolverDiagnostics &diagnostics, std::vector<SolverConstraint *> &constraints,
                         Workers &workers, bool useSimd) {
        const bool hasCcd = std::any_of(bodies.begin(), bodies.end(), [](const SolverBody &entry) {
            return entry.body->mode == BodyMode::Dynamic && !entry.body->sleeping && entry.body->continuousCollision;
        });
        for (std::size_t index = 0; index < bodies.size(); ++index)
            bodies[index].body->solverIndex = static_cast<std::uint32_t>(index);
        std::vector<PFrame> previousPoses;
        if (hasCcd) previousPoses.reserve(bodies.size());
        for (const SolverBody &entry : bodies) {
            if (hasCcd) previousPoses.push_back(entry.body->worldPose);
            integrateBody(*entry.body, gravity, deltaTime);
        }
        const SuppressedPairs suppressed{constraints};
        if (hasCcd) preventStaticTunneling(bodies, previousPoses, suppressed);

        const auto collisionStart = std::chrono::steady_clock::now();
        const CacheIndex cacheIndex{cache};
        std::vector<Contact> contactsFound = findContacts(bodies, diagnostics, suppressed, workers, useSimd, cacheIndex);
        const auto solveStart = std::chrono::steady_clock::now();
        diagnostics.collisionMilliseconds += std::chrono::duration<double, std::milli>(solveStart - collisionStart).count();
        diagnostics.contactPoints += contactsFound.size();
        for (const Contact &contact : contactsFound)
            diagnostics.maxPenetration = std::max(diagnostics.maxPenetration, contact.penetration);
        // A contact with an awake body transfers activity through the whole stack.
        // Repeat because contacts are in stable pair order, not graph order.
        bool wokeBody;
        do {
            wokeBody = false;
            for (const Contact &contact : contactsFound) {
                const auto active = [](const RigidBody &body) {
                    return (body.mode == BodyMode::Dynamic && !body.sleeping) ||
                           (body.mode == BodyMode::Kinematic &&
                            (glm::length2(body.linearVelocity) > 0.0f || glm::length2(body.angularVelocity) > 0.0f));
                };
                if (!contact.a->sleeping && !contact.b->sleeping)
                    continue;
                // Only sleeping contacts need this lookup. Scanning the cache for
                // every active contact made waking a stack quadratic per substep.
                bool newPair = !active(*contact.a) && !active(*contact.b);
                if (newPair) {
                    cacheIndex.forPair(contact.a, contact.b, [&](const Contact &old) {
                        if (old.colliderA == contact.colliderA && old.colliderB == contact.colliderB) newPair = false;
                    });
                }
                if (contact.a->sleeping && (active(*contact.b) || newPair)) {
                    contact.a->sleeping = false;
                    contact.a->sleepTime = 0.0f;
                    wokeBody = true;
                }
                if (contact.b->sleeping && (active(*contact.a) || newPair)) {
                    contact.b->sleeping = false;
                    contact.b->sleepTime = 0.0f;
                    wokeBody = true;
                }
            }
        } while (wokeBody);
        // Keep dormant contacts for island bookkeeping and event-independent wakeup,
        // but do not prepare or solve them until a connected body becomes active.
        std::vector<Contact> dormant;
        auto activeEnd = std::stable_partition(contactsFound.begin(), contactsFound.end(), [](const Contact &contact) {
            return (contact.a->mode == BodyMode::Dynamic && !contact.a->sleeping) ||
                   (contact.b->mode == BodyMode::Dynamic && !contact.b->sleeping);
        });
        dormant.assign(activeEnd, contactsFound.end());
        contactsFound.erase(activeEnd, contactsFound.end());
        const std::vector<float> targets = restitutionTargets(contactsFound);
        const std::vector<PreparedContact> prepared = prepareContacts(contactsFound);
        if (!contactsFound.empty()) warmStart(contactsFound, cache, prepared);
        for (SolverConstraint *constraint : constraints) {
            constraint->linearImpulse = glm::vec3{0.0f};
            constraint->angularImpulse = glm::vec3{0.0f};
            constraint->limitImpulse = 0.0f;
            constraint->swingImpulse = 0.0f;
            constraint->motorImpulse = 0.0f;
            constraint->forceApplied = false;
        }
        const auto prepareAll = [deltaTime](SolverConstraint *const *begin, SolverConstraint *const *end) {
            for (; begin != end; ++begin) prepareConstraint(**begin, deltaTime);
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
                                solveContactVelocity(contactsFound[index], prepared[index], targets[index]);
                });
            } else {
                for (unsigned iteration = 0; iteration < iterations; ++iteration)
                    for (std::size_t index = 0; index < contactsFound.size(); ++index)
                        solveContactVelocity(contactsFound[index], prepared[index], targets[index]);
            }
        } else {
            // Ragdolls: each figure (with whatever it is touching) is an island.
            const auto islands = workers.count() > 1 && !constraints.empty()
                ? solverIslands(bodies.size(), contactsFound, constraints) : std::vector<SolverIsland>{};
            if (islands.size() > 1) {
                workers.parallelFor(islands.size(), [&](std::size_t begin, std::size_t end) {
                    for (std::size_t island = begin; island < end; ++island) {
                        const SolverIsland &group = islands[island];
                        prepareAll(group.constraints.data(), group.constraints.data() + group.constraints.size());
                        for (unsigned iteration = 0; iteration < iterations; ++iteration) {
                            for (const std::size_t index : group.contacts)
                                solveContactVelocity(contactsFound[index], prepared[index], targets[index]);
                            for (SolverConstraint *constraint : group.constraints)
                                solveConstraint(*constraint, deltaTime);
                        }
                    }
                });
            } else {
                prepareAll(constraints.data(), constraints.data() + constraints.size());
                for (unsigned iteration = 0; iteration < iterations; ++iteration) {
                    for (std::size_t index = 0; index < contactsFound.size(); ++index)
                        solveContactVelocity(contactsFound[index], prepared[index], targets[index]);
                    for (SolverConstraint *constraint : constraints)
                        solveConstraint(*constraint, deltaTime);
                }
            }
        }
        correctPositions(contactsFound);
        contactsFound.insert(contactsFound.end(), dormant.begin(), dormant.end());
        cache = std::move(contactsFound);
        diagnostics.solverMilliseconds += std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - solveStart).count();
    }
}
