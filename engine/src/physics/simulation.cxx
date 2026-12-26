#include <cstdlib>
#include <cstdio>
#include "engine/physics/simulation.hxx"

#include <algorithm>
#include <chrono>
#include <limits>
#include <cmath>
#include <glm/gtx/quaternion.hpp>
#include <stdexcept>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "engine/core/world/world.hxx"
#include "engine/physics/detail/hull_cache.hxx"
#include "engine/physics/detail/solver.hxx"
#include "engine/physics/detail/queries.hxx"
#include "engine/physics/height_field.hxx"
#include "engine/physics/instances/physical_instance.hxx"
#include "engine/physics/instances/attachment.hxx"
#include "engine/physics/instances/constraints/ball_socket_constraint.hxx"
#include "engine/physics/instances/constraints/hinge_constraint.hxx"
#include "engine/physics/instances/constraints/motor_constraint.hxx"
#include "engine/physics/instances/constraints/prismatic_constraint.hxx"
#include "engine/physics/instances/constraints/spring_constraint.hxx"

namespace york::engine::physics {
    namespace {
        bool finite(glm::vec3 value) {
            return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
        }

        void validateSettings(const SimulationSettings &settings) {
            if (!finite(settings.gravity) || !std::isfinite(settings.fixedTimeStep) ||
                settings.fixedTimeStep <= 0.0f || settings.substeps == 0 ||
                settings.solverIterations == 0 || settings.maxStepsPerFrame == 0 ||
                settings.workerCount == 0 || settings.workerCount > 64)
                throw std::invalid_argument("invalid simulation settings");
        }

        bool matchesFilter(const Collider &collider, BodyHandle handle, const QueryFilter &filter) {
            return handle != filter.ignore &&
                   (filter.ignoreGroup == 0 || collider.filter.group != filter.ignoreGroup) &&
                   (collider.filter.category & filter.mask) != 0 &&
                   (filter.category & collider.filter.mask) != 0 &&
                   (filter.includeSensors || !collider.filter.sensor);
        }

        // True unless the segment origin + direction * [0, maxDistance] (direction
        // normalized, or zero for a point), inflated by `inflate`, provably cannot
        // meet the local box [low, high] of a collider posed at `pose`. The slab
        // interval is inclusive, an origin inside the box keeps t = 0 alive, and
        // the padding covers the float error of the pose transform.
        bool segmentMayTouchLocalBox(const PFrame &pose, glm::vec3 origin, glm::vec3 direction,
                                     float maxDistance, float inflate, glm::vec3 low, glm::vec3 high) {
            const PFrame inverse = pose.inverse();
            const glm::vec3 localOrigin = inverse.transformPoint(origin);
            const glm::vec3 localDirection = inverse.rotation * direction;
            const float magnitude = std::max({std::abs(origin.x), std::abs(origin.y), std::abs(origin.z),
                                              std::abs(pose.position.x), std::abs(pose.position.y),
                                              std::abs(pose.position.z)});
            const double pad = static_cast<double>(inflate) * 1.001 + 1e-4 +
                               6e-7 * (static_cast<double>(magnitude) + maxDistance);
            double enter = 0.0, exit = maxDistance;
            for (int axis = 0; axis < 3; ++axis) {
                const double lo = static_cast<double>(low[axis]) - pad;
                const double hi = static_cast<double>(high[axis]) + pad;
                const double o = localOrigin[axis];
                const double d = localDirection[axis];
                if (!(std::abs(d) > 1e-12)) {
                    if (o < lo || o > hi) return false;
                    continue;
                }
                double near = (lo - o) / d, far = (hi - o) / d;
                if (near > far) std::swap(near, far);
                enter = std::max(enter, near);
                exit = std::min(exit, far);
                if (enter > exit) return false;
            }
            return true;
        }

        // False only when the segment origin + direction * [0, maxDistance]
        // (direction normalized), inflated by `inflate`, cannot touch the
        // collider: a cheap bounding reject ahead of the exact query. Hulls
        // use their certified local box when the cook has one; otherwise they
        // are never rejected here.
        bool mayReach(const Collider &collider, const PFrame &bodyPose, glm::vec3 origin, glm::vec3 direction,
                      float maxDistance, float inflate, const detail::CookedHull *cooked = nullptr,
                      bool sweep = false) {
            float radius = 0.0f;
            if (const auto *sphere = std::get_if<Shapes::Sphere>(&collider.geometry)) {
                radius = sphere->radius;
            } else if (const auto *box = std::get_if<Shapes::Box>(&collider.geometry)) {
                radius = 0.5f * std::sqrt(box->length * box->length + box->width * box->width + box->height * box->height);
            } else if (const auto *capsule = std::get_if<Shapes::Capsule>(&collider.geometry)) {
                radius = capsule->radius + 0.5f * capsule->height;
            } else {
                if (cooked == nullptr || !cooked->raysReady ||
                    !(sweep ? cooked->sweepBoundCertified : cooked->rayBoundCertified))
                    return true;
                const PFrame pose = compose(bodyPose, collider.localPose);
                const float extra = sweep ? inflate + 1e-5f : inflate;
                const bool reach = segmentMayTouchLocalBox(
                    pose, origin, direction, maxDistance, extra,
                    sweep ? cooked->sweepBoundMin : cooked->rayBoundMin,
                    sweep ? cooked->sweepBoundMax : cooked->rayBoundMax);
                if (!reach)
                    detail::hullCounters().prunedHullTests.fetch_add(1, std::memory_order_relaxed);
                return reach;
            }
            const glm::vec3 center = bodyPose.position + bodyPose.rotation * collider.localPose.position;
            const float along = glm::clamp(glm::dot(center - origin, direction), 0.0f, maxDistance);
            const glm::vec3 offset = origin + direction * along - center;
            // Generous slack so rounding can never reject a true hit.
            const float reach = (radius + inflate) * 1.001f + 1e-4f;
            return glm::dot(offset, offset) <= reach * reach;
        }

        glm::mat3 worldInverseInertia(const RigidBody &body) {
            const glm::mat3 rotation = glm::mat3_cast(body.worldPose.rotation);
            return rotation * body.inverseInertiaLocal * glm::transpose(rotation);
        }

        bool isInside(const Instance &instance, const Instance &ancestor) {
            for (const Instance *node = &instance; node != nullptr; node = node->parent())
                if (node == &ancestor)
                    return true;
            return false;
        }

        std::size_t treeDepth(const Instance &instance) {
            std::size_t depth = 0;
            for (const Instance *node = instance.parent(); node != nullptr; node = node->parent())
                ++depth;
            return depth;
        }

        PFrame localFrameForWorldPose(const PhysicalInstance &instance, const PFrame &worldPose) {
            for (Instance *parent = instance.parent(); parent != nullptr; parent = parent->parent()) {
                if (auto *positional = PositionalInstance::cast(parent))
                    return compose(positional->worldPFrame().inverse(), worldPose);
            }
            return worldPose;
        }
    }

    class Simulation::Impl {
    public:
        struct Entry {
            PhysicalInstance *instance{};
            RigidBody body{};
            Event<>::Connection changed;
            Event<PFrame, PFrame>::Connection transform;
            Event<Instance *>::Connection destroying;
            std::optional<PFrame> kinematicTarget;
            // Ticks left to get there.
            unsigned kinematicTicks{1};
            // Where this tick takes it. Its share of the move is spent as the tick begins,
            // so a target set by a listener during the tick is left whole for the next.
            std::optional<PFrame> kinematicStep;
            // Shared cooked data per collider (null for primitives), in
            // collider order; rebuilt whenever the body's colliders are.
            std::vector<std::shared_ptr<detail::CookedHull>> cooked;
            // The instance's inverse world frame, as read while snapshotting tick `inverseTick`.
            PFrame inverseFrame;
            std::uint64_t inverseTick{0};
            // Where the last tick took it from and to (showBetweenTicks).
            PFrame tickedFrom, tickedTo;
        };

        // Moves every dynamic body's Instance to `pose(entry)`, parents first.
        template<typename Pose> void showBodies(const Pose &pose) {
            for (const auto &[depth, id] : writeback) {
                const auto found = entries.find(id);
                if (found == entries.end() || found->second.body.mode != BodyMode::Dynamic)
                    continue;
                Entry &entry = found->second;
                const PFrame wanted = pose(entry);
                const PFrame shown = entry.instance->worldPFrame();
                if (shown.position == wanted.position && shown.rotation == wanted.rotation)
                    continue;
                const PFrame local = localFrameForWorldPose(*entry.instance, wanted);
                writing = id;
                entry.instance->setLocalPFrame(local);
                writing = 0;
            }
        }
        bool betweenTicks{false};

        void cookColliders(Entry &entry) {
            // The old handles stay alive until the new list is complete: the cache holds
            // weak references, so an unchanged hull is found again instead of recooked.
            std::vector<std::shared_ptr<detail::CookedHull>> cooked(entry.body.colliders.size());
            for (std::size_t index = 0; index < entry.body.colliders.size(); ++index)
                if (const auto *hull = std::get_if<Shapes::ConvexHull>(&entry.body.colliders[index].geometry);
                    hull != nullptr && hull->points.size() >= 4 &&
                    hull->points.size() <= detail::CookedHull::kMaxPoints)
                    cooked[index] = hullCache.intern(*hull);
            entry.cooked = std::move(cooked);
        }
        detail::HullCache hullCache;

        struct ConstraintEntry {
            Constraint *instance{};
            std::uint64_t revision{};
            std::uint64_t bodyA{};
            std::uint64_t bodyB{};
            // The attachments this entry is filed under in constraintsByAttachment.
            const Instance *indexedA{};
            const Instance *indexedB{};
            // Whether the joint was enabled when it was last filed.
            bool linked{};
            Event<>::Connection changed;
            Event<Instance *>::Connection destroying;
        };

        struct AttachmentEntry {
            Event<PFrame, PFrame>::Connection transform;
            Event<PFrame, PFrame>::Connection localTransform;
            // The frame in its body's space, as read while snapshotting tick `bodyTick`.
            PFrame bodyFrame;
            std::uint64_t bodyTick{0};
        };

        using ContactKey = std::tuple<std::uint64_t, std::uint64_t, std::size_t, std::size_t>;

        explicit Impl(Simulation &owner, World &world, SimulationSettings settings)
            : owner{owner}, world{world}, settings{settings}, workers{std::make_unique<detail::Workers>(settings.workerCount)} {
            validateSettings(settings);
            selectExperiments(requestedExperiments(settings));
            reparenting = world.DescendantReparenting.connect(
                [this](Instance *root, Instance *newParent) {
                    if (root == nullptr || newParent == nullptr || !isInside(*newParent, this->world))
                        return;
                    movingWithinWorld.insert(root);
                    for (Instance *descendant : root->descendants())
                        movingWithinWorld.insert(descendant);
                });
            added = world.DescendantAdded.connect([this](Instance *, Instance *instance) {
                if (instance == nullptr)
                    return;
                trackHeightField(*instance);
                // UI, lights, sounds and the like are nothing to the solver:
                // they must not cost a constraint pass each (a HUD is hundreds).
                if (!isPhysical(*instance)) {
                    movingWithinWorld.erase(instance);
                    return;
                }
                if (movingWithinWorld.erase(instance) != 0) {
                    const auto id = instanceIds.find(instance);
                    if (id != instanceIds.end()) {
                        Entry &entry = entries.at(id->second);
                        entry.body.worldPose = entry.instance->worldPFrame();
                        poseEdited(id->second, entry.body);
                        invalidateContacts(entry.body, id->second);
                    }
                } else {
                    track(*instance);
                }
                if (dynamic_cast<Attachment *>(instance)) invalidateConstraintSnapshots(*instance);
                wakeConstraints();
            });
            removing = world.DescendantRemoving.connect([this](Instance *, Instance *instance) {
                if (instance != nullptr)
                    if (const auto *field = dynamic_cast<const HeightFieldSource *>(instance))
                        std::erase(heightFields, field);
                if (instance != nullptr && isPhysical(*instance)) {
                    if (dynamic_cast<Attachment *>(instance)) invalidateConstraintSnapshots(*instance);
                    wakeConstraints();
                    if (!movingWithinWorld.contains(instance)) untrack(*instance);
                }
            });
            for (Instance *instance : world.descendants()) {
                trackHeightField(*instance);
                track(*instance);
            }
            terrainBody.mode = BodyMode::Static;
        }

        void trackHeightField(Instance &instance) {
            const auto *field = dynamic_cast<const HeightFieldSource *>(&instance);
            if (field != nullptr && std::find(heightFields.begin(), heightFields.end(), field) == heightFields.end())
                heightFields.push_back(field);
        }

        // Ground under every dynamic collider: a thin static box on the
        // surface's tangent plane, sized past the collider's footprint. The
        // highest field wins where fields overlap. Collider slots follow the
        // stable body order, so contact warm starting matches tick to tick.
        void layTerrain(const std::vector<std::uint64_t> &order) {
            terrainBody.colliders.clear();
            if (heightFields.empty())
                return;
            constexpr float thickness = 1.0f;
            constexpr float reach = 0.35f; // how far above the ground a collider is still given a patch
            for (const std::uint64_t id : order) {
                const RigidBody &body = entries.at(id).body;
                if (body.mode != BodyMode::Dynamic)
                    continue;
                for (const Collider &collider : body.colliders) {
                    if (collider.filter.sensor)
                        continue;
                    const detail::Aabb box = detail::bounds(collider, body.worldPose);
                    const glm::vec3 centre = (box.minimum + box.maximum) * 0.5f;
                    float height = 0.0f;
                    glm::vec3 normal{0.0f, 1.0f, 0.0f};
                    float friction = 0.8f;
                    bool found = false;
                    for (const HeightFieldSource *field : heightFields) {
                        float h;
                        glm::vec3 n;
                        if (field->sampleSurface(centre.x, centre.z, h, n) && (!found || h > height)) {
                            height = h;
                            normal = glm::length(n) > 1e-6f ? glm::normalize(n) : glm::vec3{0.0f, 1.0f, 0.0f};
                            friction = field->surfaceFriction();
                            found = true;
                        }
                    }
                    if (!found || box.minimum.y > height + reach)
                        continue;
                    const float footprint = std::max(box.maximum.x - box.minimum.x, box.maximum.z - box.minimum.z) + 0.6f;
                    Collider patch;
                    // Box is {length (x), width (z), height (y)}: the slab is
                    // `thickness` deep so its top face lies on the surface.
                    patch.geometry = Shapes::Box{.length = footprint, .width = footprint, .height = thickness};
                    const glm::vec3 surface{centre.x, height, centre.z};
                    const glm::quat tilt = glm::rotation(glm::vec3{0.0f, 1.0f, 0.0f}, normal);
                    patch.localPose = PFrame{surface - normal * (thickness * 0.5f), tilt};
                    patch.material.friction = friction;
                    terrainBody.colliders.push_back(std::move(patch));
                }
            }
        }

        ~Impl() {
            reparenting.disconnect();
            added.disconnect();
            removing.disconnect();
            while (!constraintEntries.empty())
                untrack(*constraintEntries.begin()->second.instance);
            while (!attachments.empty())
                untrack(*attachments.begin()->first);
            while (!entries.empty())
                untrack(*entries.begin()->second.instance);
        }

        void track(Instance &instance) {
            if (auto *constraint = dynamic_cast<Constraint *>(&instance)) {
                if (!constraintIds.contains(constraint)) {
                    const std::uint64_t id = nextConstraintId++;
                    ConstraintEntry entry;
                    entry.instance = constraint;
                    entry.changed = constraint->ConstraintChanged.connect([this, id] {
                        const auto found = constraintEntries.find(id);
                        if (found == constraintEntries.end()) return;
                        ++found->second.revision;
                        // Only what it joins and whether it does shapes the wake graph.
                        // Muscles change their strength every tick.
                        ConstraintEntry &entry = found->second;
                        if (entry.linked != entry.instance->enabled() || entry.indexedA != entry.instance->attachmentA() ||
                            entry.indexedB != entry.instance->attachmentB())
                            dirtyWakeLinks();
                        fileConstraint(id, entry);
                        wakeConstraint(entry);
                    });
                    entry.destroying = constraint->Destroying.connect([this, constraint](Instance *) {
                        untrack(*constraint);
                    });
                    constraintIds.emplace(constraint, id);
                    const auto inserted = constraintEntries.emplace(id, std::move(entry));
                    fileConstraint(id, inserted.first->second);
                    dirtyWakeLinks();
                }
                return;
            }
            if (auto *attachment = dynamic_cast<Attachment *>(&instance)) {
                if (!attachments.contains(attachment)) {
                    AttachmentEntry entry;
                    entry.transform = attachment->WorldPFrameChanged.connect([this, attachment](PFrame, PFrame) {
                        if (writing == 0) {
                            // Only the constraints that use this attachment
                            // need refreshing and waking. Waking every
                            // constraint in the world for every attachment on
                            // a moved body made a ragdoll reset quadratic.
                            invalidateConstraintSnapshots(*attachment);
                            wakeConstraintsUsing(*attachment);
                        }
                    });
                    entry.localTransform = attachment->PFrameChanged.connect([this, attachment](PFrame, PFrame) {
                        invalidateConstraintSnapshots(*attachment);
                        wakeConstraints();
                    });
                    attachments.emplace(attachment, std::move(entry));
                }
                return;
            }
            auto *physical = dynamic_cast<PhysicalInstance *>(&instance);
            if (physical == nullptr || ids.contains(physical))
                return;

            const std::uint64_t id = nextId++;
            Entry entry;
            entry.instance = physical;
            entry.body = makeRigidBody(physical->physicsDescription(), physical->worldPFrame());
            cookColliders(entry);
            entry.changed = physical->PhysicsChanged.connect([this, id] { refresh(id); });
            entry.transform = physical->WorldPFrameChanged.connect([this, id](PFrame frame, PFrame) {
                const auto found = entries.find(id);
                if (found == entries.end() || writing == id)
                    return;
                const auto writer = entries.find(writing);
                if (writer != entries.end() && found->second.body.mode == BodyMode::Dynamic &&
                    isInside(*found->second.instance, *writer->second.instance))
                    return;
                found->second.body.worldPose = frame;
                found->second.kinematicTarget.reset();
                found->second.kinematicStep.reset();
                poseEdited(id, found->second.body);
                invalidateContacts(found->second.body, id);
            });
            entry.destroying = physical->Destroying.connect([this, physical](Instance *) {
                untrack(*physical);
            });
            ids.emplace(physical, id);
            instanceIds.emplace(&instance, id);
            dirtyWakeLinks();
            const auto inserted = entries.emplace(id, std::move(entry));
            // Entries live in hash nodes, so the body's address is stable until untrack.
            bodyHandles.emplace(&inserted.first->second.body, id);
            orderDirty = true;
            ++queryVersion; ++staticEpoch;
        }

        // The wake graph (dynamic neighbours through cached contacts, and through enabled
        // constraints), kept between edits instead of rebuilt for each one. Everything
        // that can change it marks it stale; erasing a body's contacts removes just
        // those edges. A ragdoll reset edits dozens of bodies in one call.
        struct WakeLinks {
            using Map = std::unordered_map<const RigidBody *, std::vector<RigidBody *>>;
            Map contact, constraint;
            bool valid{false};
            // Joints change far less often than contacts, which every tick replaces.
            bool constraintsValid{false};
        } wakeLinks;

        void dirtyWakeLinks() { wakeLinks.valid = wakeLinks.constraintsValid = false; }
        void dirtyContactLinks() { wakeLinks.valid = false; }
        std::vector<RigidBody *> wakeScratch;
        std::uint32_t windowGeneration{0};

        static void linkBodies(WakeLinks::Map &map, const RigidBody *from, RigidBody *to) {
            if (to->mode == BodyMode::Dynamic) map[from].push_back(to);
        }

        void ensureConstraintLinks() {
            if (wakeLinks.constraintsValid) return;
            wakeLinks.constraint.clear();
            for (const auto &[id, joint] : constraintEntries) {
                (void)id;
                if (!joint.instance->enabled()) continue;
                const auto a = entries.find(joint.bodyA);
                const auto b = entries.find(joint.bodyB);
                if (a == entries.end() || b == entries.end()) continue;
                linkBodies(wakeLinks.constraint, &a->second.body, &b->second.body);
                linkBodies(wakeLinks.constraint, &b->second.body, &a->second.body);
            }
            wakeLinks.constraintsValid = true;
        }

        void ensureWakeLinks() {
            if (wakeLinks.valid && wakeLinks.constraintsValid) return;
            ensureConstraintLinks();
            wakeLinks.contact.clear();
            for (const detail::Contact &contact : contactCache) {
                linkBodies(wakeLinks.contact, contact.a, contact.b);
                linkBodies(wakeLinks.contact, contact.b, contact.a);
            }
            wakeLinks.valid = true;
            // A new window of edits: bodies marked with this generation have been reset along with
            // everything reachable from them, so an edit that lands on one has nothing left to walk.
            windowGeneration = nextWakeGeneration();
        }

        // The cached contacts of `body` have just been erased.
        void forgetContactLinks(const RigidBody *body) {
            if (!wakeLinks.valid) return;
            const auto found = wakeLinks.contact.find(body);
            if (found == wakeLinks.contact.end()) return;
            for (RigidBody *other : found->second) {
                const auto neighbour = wakeLinks.contact.find(other);
                if (neighbour != wakeLinks.contact.end())
                    std::erase(neighbour->second, body);
            }
            wakeLinks.contact.erase(found);
        }

        // Marks everything reachable from the frontier (through dynamic bodies) with a fresh
        // generation, appending each newly marked body to `affected` (the seeds are
        // marked by the caller). No hashing: the mark lives on the body.
        std::uint32_t wakeGeneration{0};
        std::uint32_t nextWakeGeneration() {
            if (++wakeGeneration == 0) {
                for (auto &[id, entry] : entries) entry.body.wakeMark = 0;
                wakeGeneration = 1;
            }
            return wakeGeneration;
        }

        void reachFrom(std::uint32_t generation, std::vector<RigidBody *> &affected) {
            for (std::size_t at = 0; at < affected.size(); ++at) {
                const RigidBody *next = affected[at];
                for (const WakeLinks::Map *map : {&wakeLinks.contact, &wakeLinks.constraint}) {
                    const auto found = map->find(next);
                    if (found == map->end()) continue;
                    for (RigidBody *other : found->second)
                        if (other->wakeMark != generation) {
                            other->wakeMark = generation;
                            affected.push_back(other);
                        }
                }
            }
        }

        void invalidateContacts(RigidBody &body, std::uint64_t bodyId) {
            // A removed or edited support must wake its former contact island.
            body.sleeping = false;
            body.sleepTime = 0.0f;
            // Whoever posed it meant to: do not pull it back to where it gripped.
            body.grips.clear();
            // A posed mesh or accessory with no incident edges cannot wake another
            // body: no cached contact touches it and no enabled constraint leads from
            // it to a dynamic body (the same edges the graph below walks). Animated
            // figures are posed every tick: the contact half is not built for them.
            ensureConstraintLinks();
            if (!wakeLinks.constraint.contains(&body) &&
                std::ranges::none_of(contactCache, [&](const auto &c) { return c.a == &body || c.b == &body; }))
                return;
            // Everything reachable from `body` through contacts and enabled
            // constraints, stepping only onto dynamic bodies.
            ensureWakeLinks();
            if (body.wakeMark != windowGeneration) {
                // Bodies already marked in this window were reset with everything reachable
                // from them (the graph only loses edges meanwhile), so the walk stops there.
                wakeScratch.assign(1, &body);
                body.wakeMark = windowGeneration;
                reachFrom(windowGeneration, wakeScratch);
                for (RigidBody *reached : wakeScratch) {
                    reached->sleeping = false;
                    reached->sleepTime = 0.0f;
                }
            }
            std::erase_if(contactCache, [&body](const detail::Contact &contact) {
                return contact.a == &body || contact.b == &body;
            });
            forgetContactLinks(&body);
        }

        void untrack(Instance &instance) {
            if (auto *constraint = dynamic_cast<Constraint *>(&instance)) {
                const auto found = constraintIds.find(constraint);
                if (found == constraintIds.end()) return;
                ConstraintEntry &entry = constraintEntries.at(found->second);
                wakeConstraint(entry);
                entry.changed.disconnect();
                entry.destroying.disconnect();
                {
                    // Unfile before the entry goes: pretend both attachments were cleared.
                    for (const Instance *slot : {entry.indexedA, entry.indexedB}) {
                        if (slot == nullptr) continue;
                        const auto filed = constraintsByAttachment.find(slot);
                        if (filed == constraintsByAttachment.end()) continue;
                        std::erase(filed->second, found->second);
                        if (filed->second.empty()) constraintsByAttachment.erase(filed);
                    }
                }
                constraintEntries.erase(found->second);
                dirtyWakeLinks();
                constraintIds.erase(found);
                return;
            }
            if (auto *attachment = dynamic_cast<Attachment *>(&instance)) {
                const auto found = attachments.find(attachment);
                if (found == attachments.end()) return;
                found->second.transform.disconnect();
                found->second.localTransform.disconnect();
                attachments.erase(found);
                return;
            }
            const auto found = instanceIds.find(&instance);
            if (found == instanceIds.end())
                return;

            const std::uint64_t id = found->second;
            Entry &entry = entries.at(id);
            PhysicalInstance *physical = entry.instance;
            invalidateContacts(entry.body, id);
            entry.changed.disconnect();
            entry.transform.disconnect();
            entry.destroying.disconnect();
            if (const auto live = entries.find(id); live != entries.end()) {
                const RigidBody *retired = &live->second.body;
                bodyHandles.erase(retired);
                // A later body may be created at this address: it must not inherit these
                // impulses, nor the grips other bodies hold on it (dropped before the next solve).
                retiredBodies.insert(retired);
                std::erase_if(tickContacts, [retired](const auto &contact) {
                    return contact.first.first == retired || contact.first.second == retired;
                });
            }
            dirtyWakeLinks();
            entries.erase(id);
            orderDirty = true;
            movedStatics.erase(id);
            ++queryVersion; ++staticEpoch;
            ids.erase(physical);
            instanceIds.erase(found);
            movingWithinWorld.erase(&instance);
        }

        std::uint64_t attachmentBody(const Attachment *attachment) const {
            if (!attachment || attachment->isDestroying() || attachment->isDestroyed() ||
                !isInside(*attachment, world)) return 0;
            PhysicalInstance *physical = attachment->physicalOwner();
            if (!physical || physical->isDestroying() || physical->isDestroyed()) return 0;
            const auto found = ids.find(physical);
            return found == ids.end() ? 0 : found->second;
        }

        // Bodies, attachments and constraints: the instances the solver tracks.
        static bool isPhysical(const Instance &instance) {
            return dynamic_cast<const PhysicalInstance *>(&instance) != nullptr ||
                   dynamic_cast<const Attachment *>(&instance) != nullptr ||
                   dynamic_cast<const Constraint *>(&instance) != nullptr;
        }

        // Waking is queued and done once per tick (flushWakes): each wake walks
        // the whole contact and constraint graph, and building or tearing down
        // a ragdoll asks for thousands of them in one script call.
        void wakeBody(std::uint64_t id) {
            if (id != 0 && entries.contains(id)) pendingWakes.insert(id);
        }

        void flushWakes() {
            if (pendingWakes.empty())
                return;
            std::unordered_set<const RigidBody *> seeds;
            for (const std::uint64_t id : pendingWakes) {
                const auto found = entries.find(id);
                if (found != entries.end()) seeds.insert(&found->second.body);
            }
            pendingWakes.clear();
            if (seeds.empty())
                return;
            // Bodies already awake keep their island awake by themselves (the
            // tick propagates activity along constraints and contacts): only a
            // sleeping one needs the walk. Their cached contacts still go, as
            // they always did when woken.
            bool anySleeping = false;
            for (const RigidBody *seed : seeds) anySleeping = anySleeping || seed->sleeping;
            if (!anySleeping) {
                std::erase_if(contactCache, [&seeds](const detail::Contact &contact) {
                    return seeds.contains(contact.a) || seeds.contains(contact.b);
                });
                for (const RigidBody *seed : seeds) forgetContactLinks(seed);
                return;
            }
            // As invalidateContacts, from every seed at once.
            ensureWakeLinks();
            const std::uint32_t generation = nextWakeGeneration();
            wakeScratch.clear();
            for (const RigidBody *seed : seeds) {
                RigidBody *mutableSeed = const_cast<RigidBody *>(seed);
                mutableSeed->wakeMark = generation;
                wakeScratch.push_back(mutableSeed);
            }
            reachFrom(generation, wakeScratch);
            for (RigidBody *reached : wakeScratch) {
                reached->sleeping = false;
                reached->sleepTime = 0.0f;
            }
            std::erase_if(contactCache, [&seeds](const detail::Contact &contact) {
                return seeds.contains(contact.a) || seeds.contains(contact.b);
            });
            for (const RigidBody *seed : seeds) forgetContactLinks(seed);
        }

        void wakeConstraint(const ConstraintEntry &entry) {
            wakeBody(entry.bodyA);
            wakeBody(entry.bodyB);
            wakeBody(attachmentBody(entry.instance->attachmentA()));
            wakeBody(attachmentBody(entry.instance->attachmentB()));
        }

        // Reverse adjacency: the constraints each attachment serves. Kept in step with
        // ConstraintChanged (which fires on every attachment edit), so a moved attachment
        // reaches its own constraints instead of every constraint in the world.
        std::unordered_map<const Instance *, std::vector<std::uint64_t>> constraintsByAttachment;

        void fileConstraint(std::uint64_t id, ConstraintEntry &entry) {
            const auto unfile = [&](const Instance *&slot) {
                if (slot == nullptr) return;
                const auto found = constraintsByAttachment.find(slot);
                if (found != constraintsByAttachment.end()) {
                    std::erase(found->second, id);
                    if (found->second.empty()) constraintsByAttachment.erase(found);
                }
                slot = nullptr;
            };
            entry.linked = entry.instance->enabled();
            const Instance *a = entry.instance->attachmentA(), *b = entry.instance->attachmentB();
            if (entry.indexedA == a && entry.indexedB == b) return;
            unfile(entry.indexedA);
            unfile(entry.indexedB);
            if (a != nullptr) constraintsByAttachment[a].push_back(id);
            if (b != nullptr && b != a) constraintsByAttachment[b].push_back(id);
            entry.indexedA = a;
            entry.indexedB = b;
        }

        template <typename Visit>
        void forConstraintsUsing(const Instance &attachment, Visit &&visit) {
            const auto found = constraintsByAttachment.find(&attachment);
            if (found == constraintsByAttachment.end()) return;
            // A visit may change filings (wakes only queue), so walk a copy of the small list.
            const std::vector<std::uint64_t> ids = found->second;
            for (const std::uint64_t id : ids) {
                const auto entry = constraintEntries.find(id);
                if (entry != constraintEntries.end()) visit(entry->second);
            }
        }

        void invalidateConstraintSnapshots(const Instance &changed) {
            forConstraintsUsing(changed, [](ConstraintEntry &entry) { ++entry.revision; });
        }

        void wakeConstraintsUsing(const Instance &attachment) {
            forConstraintsUsing(attachment, [this](ConstraintEntry &entry) { wakeConstraint(entry); });
        }

        void wakeConstraints() {
            for (const auto &[id, entry] : constraintEntries) {
                (void)id;
                wakeConstraint(entry);
            }
        }

        // Numerical alternatives (YORK_PHYSICS_EXPERIMENTS or settings.experiments), parsed on
        // construction and on settings changes; an invalid list throws before anything runs.
        SolverOptions experimentOptions;
        static SolverOptions requestedExperiments(const SimulationSettings &settings) {
            const char *env = std::getenv("YORK_PHYSICS_EXPERIMENTS");
            return parseSolverOptions(!settings.experiments.empty() ? settings.experiments
                                      : env != nullptr ? std::string{env} : std::string{});
        }
        void selectExperiments(const SolverOptions &options) {
            experimentOptions = options;
            substepCache.options = options;
        }

        // Numbers the ticks' snapshot passes; frames cached by an earlier one are stale.
        std::uint64_t snapshotTick{0};

        void snapshotConstraint(std::uint64_t id, ConstraintEntry &entry) {
            Constraint &source = *entry.instance;
            const std::uint64_t bodyA = attachmentBody(source.attachmentA());
            const std::uint64_t bodyB = attachmentBody(source.attachmentB());
            // An attachment moved to another body raises no change of the joint.
            if (bodyA != entry.bodyA || bodyB != entry.bodyB) dirtyWakeLinks();
            entry.bodyA = bodyA;
            entry.bodyB = bodyB;
            if (!source.enabled() || !entry.bodyA || !entry.bodyB || entry.bodyA == entry.bodyB)
                return;
            Entry &ownerA = entries.at(entry.bodyA);
            Entry &ownerB = entries.at(entry.bodyB);
            RigidBody &a = ownerA.body;
            RigidBody &b = ownerB.body;
            // Rows and inertia tensors make a snapshot large. Construct
            // directly in the reserved tick storage instead of copying it.
            auto &snapshot = tickSnapshots.emplace_back();
            snapshot.first = id;
            auto &joint = snapshot.second;
            joint.a = &a;
            joint.b = &b;
            joint.kind = source.kind();
            joint.reciprocalRows = experimentOptions.reciprocal;
            joint.motorLdlt = experimentOptions.motorLdlt;
            joint.limitTest = experimentOptions.limitTest;
            joint.socketStrategy = static_cast<std::uint8_t>(experimentOptions.socket);
            joint.collideConnected = source.collideConnected();
            joint.breakForce = source.breakForce();
            joint.breakTorque = source.breakTorque();
            // The kind says which class it is: no cast chain per constraint per tick.
            const ConstraintKind kind = joint.kind;
            if (kind == ConstraintKind::BallSocket) {
                auto *ball = static_cast<BallSocketConstraint *>(&source);
                joint.limitsEnabled = ball->limitsEnabled();
                joint.maxSwing = ball->maxSwing();
                joint.lowerLimit = ball->lowerTwist();
                joint.upperLimit = ball->upperTwist();
                if (joint.limitTest && joint.limitsEnabled) {
                    // Valid only well inside the wrap: bounds near +-pi use the original code.
                    const float kEdge = 3.14159265f - 1e-3f;
                    joint.limitTrigReady = std::isfinite(joint.maxSwing) && joint.maxSwing >= 0.0f && joint.maxSwing < kEdge &&
                                           std::isfinite(joint.lowerLimit) && std::isfinite(joint.upperLimit) &&
                                           std::abs(joint.lowerLimit) < kEdge && std::abs(joint.upperLimit) < kEdge;
                    if (joint.limitTrigReady) {
                        joint.limitTrig[0] = std::sin(joint.maxSwing);
                        joint.limitTrig[1] = std::cos(joint.maxSwing);
                        joint.limitTrig[2] = std::sin(joint.lowerLimit * 0.5f);
                        joint.limitTrig[3] = std::cos(joint.lowerLimit * 0.5f);
                        joint.limitTrig[4] = std::sin(joint.upperLimit * 0.5f);
                        joint.limitTrig[5] = std::cos(joint.upperLimit * 0.5f);
                    }
                }
            } else if (kind == ConstraintKind::Hinge) {
                auto *hinge = static_cast<HingeConstraint *>(&source);
                joint.motorEnabled = hinge->motorEnabled();
                joint.motorSpeed = hinge->motorSpeed();
                joint.maxTorque = hinge->maxTorque();
                joint.limitsEnabled = hinge->limitsEnabled();
                joint.lowerLimit = hinge->lowerLimit();
                joint.upperLimit = hinge->upperLimit();
            } else if (kind == ConstraintKind::Prismatic) {
                auto *prismatic = static_cast<PrismaticConstraint *>(&source);
                joint.motorEnabled = prismatic->motorEnabled();
                joint.motorSpeed = prismatic->motorSpeed();
                joint.maxForce = prismatic->maxForce();
                joint.limitsEnabled = prismatic->limitsEnabled();
                joint.lowerLimit = prismatic->lowerLimit();
                joint.upperLimit = prismatic->upperLimit();
            } else if (kind == ConstraintKind::Spring) {
                auto *spring = static_cast<SpringConstraint *>(&source);
                joint.restLength = spring->restLength();
                joint.stiffness = spring->stiffness();
                joint.damping = spring->damping();
                joint.maxForce = spring->maxForce();
            } else if (kind == ConstraintKind::Motor) {
                auto *motor = static_cast<MotorConstraint *>(&source);
                joint.target = motor->target();
                joint.maxForce = motor->maxForce();
                joint.maxTorque = motor->maxTorque();
                joint.stiffness = motor->stiffness();
                joint.damping = motor->damping();
            }
            // No anchor positions are needed for collision filters.
            if (kind == ConstraintKind::Spring && joint.stiffness == 0 && joint.damping == 0) return;
            // Where each attachment sits on its body: once per tick however many joints
            // share it, all together in placeAttachments.
            const auto place = [this](Attachment &attachment, Entry &owner) {
                AttachmentEntry &cached = attachments.at(&attachment); // in the world, so tracked
                if (cached.bodyTick != snapshotTick) {
                    cached.bodyTick = snapshotTick;
                    tickPlaces.push_back({&attachment, &cached, &owner});
                    if (owner.inverseTick != snapshotTick) {
                        owner.inverseTick = snapshotTick;
                        tickOwners.push_back(&owner);
                    }
                }
                return &cached;
            };
            const AttachmentEntry *first = place(*source.attachmentA(), ownerA);
            tickJointPlaces.push_back({tickSnapshots.size() - 1, first, place(*source.attachmentB(), ownerB)});
        }

        // Resolves through the Instance tree to include nested positional parents. Only
        // reads it: the bodies side by side, then their attachments.
        void placeAttachments() {
            const auto owners = [this](const std::size_t begin, const std::size_t end) {
                for (std::size_t at = begin; at < end; ++at)
                    tickOwners[at]->inverseFrame = tickOwners[at]->instance->worldPFrame().inverse();
            };
            const auto places = [this](const std::size_t begin, const std::size_t end) {
                for (std::size_t at = begin; at < end; ++at) {
                    const AttachmentPlace &place = tickPlaces[at];
                    place.entry->bodyFrame = compose(place.owner->inverseFrame, place.attachment->worldPFrame());
                }
            };
            if (tickPlaces.size() >= 128) {
                workers->parallelFor(tickOwners.size(), owners);
                workers->parallelFor(tickPlaces.size(), places);
            } else {
                owners(0, tickOwners.size());
                places(0, tickPlaces.size());
            }
            for (const JointPlace &joint : tickJointPlaces) {
                tickSnapshots[joint.snapshot].second.localA = joint.a->bodyFrame;
                tickSnapshots[joint.snapshot].second.localB = joint.b->bodyFrame;
            }
        }

        void refresh(std::uint64_t id) {
            const auto found = entries.find(id);
            if (found == entries.end())
                return;
            Entry &entry = found->second;
            invalidateContacts(entry.body, id);
            RigidBody next = makeRigidBody(entry.instance->physicsDescription(), entry.body.worldPose);
            next.linearVelocity = entry.body.linearVelocity;
            next.angularVelocity = entry.body.angularVelocity;
            next.force = entry.body.force;
            next.torque = entry.body.torque;
            // Handed out only when the solver's static data is made again, which a changed
            // property does not ask for: lost here, the body is solved with the mass and
            // place of whichever is first, and a ragdoll flies apart.
            next.solverIndex = entry.body.solverIndex;
            // The solver's static data holds box slots per body and no filters or masses, so
            // a moving body that stays one, with as many colliders, leaves it as it was.
            if (entry.body.mode == BodyMode::Static || next.mode == BodyMode::Static ||
                entry.body.colliders.size() != next.colliders.size())
                ++staticEpoch;
            entry.body = std::move(next);
            dirtyWakeLinks();
            cookColliders(entry);
            ++queryVersion;
            if (entry.body.mode != BodyMode::Kinematic) {
                entry.kinematicTarget.reset();
                entry.kinematicStep.reset();
            }
        }

        RigidBody &require(BodyHandle handle) {
            const auto found = entries.find(handle.value);
            if (found == entries.end())
                throw std::invalid_argument("invalid physics body handle");
            return found->second.body;
        }

        void dispatchContactEvents(const std::vector<std::uint64_t> &order,
                                   const std::set<std::pair<std::uint64_t, std::uint64_t>> &suppressed) {
            std::map<ContactKey, ContactEvent> current;
            std::vector<RigidBody *> bodies;
            bodies.reserve(order.size());
            for (const std::uint64_t id : order)
                bodies.push_back(&entries.at(id).body);
            for (const auto &[first, second] : detail::candidatePairs(bodies, settings.useSimd, false)) {
                if (suppressed.contains({order[first], order[second]})) continue;
                const auto a = entries.find(order[first]);
                const auto b = entries.find(order[second]);
                    for (std::size_t indexA = 0; indexA < a->second.body.colliders.size(); ++indexA) {
                        const auto &colliderA = a->second.body.colliders[indexA];
                        for (std::size_t indexB = 0; indexB < b->second.body.colliders.size(); ++indexB) {
                            const auto &colliderB = b->second.body.colliders[indexB];
                            if (!filtersCollide(colliderA.filter, colliderB.filter))
                                continue;
                            detail::ShapeContact hit;
                            if (!detail::intersect(colliderA, a->second.body.worldPose,
                                                   colliderB, b->second.body.worldPose, hit))
                                continue;
                            const ContactKey key{order[first], order[second], indexA, indexB};
                            current.emplace(key, ContactEvent{BodyHandle{order[first]}, BodyHandle{order[second]},
                                indexA, indexB, hit.point, hit.normal, colliderA.filter.sensor || colliderB.filter.sensor});
                        }
                    }
            }
            std::vector<std::pair<ContactEvent, bool>> notifications;
            for (const auto &[key, event] : current)
                notifications.emplace_back(event, activeContacts.contains(key));
            std::vector<ContactEvent> ended;
            for (const auto &[key, event] : activeContacts)
                if (!current.contains(key)) ended.push_back(event);
            activeContacts = std::move(current);
            for (const auto &[event, persisted] : notifications) {
                if (!entries.contains(event.a.value) || !entries.contains(event.b.value))
                    continue;
                if (persisted) owner.ContactPersist.fire(event);
                else owner.ContactBegin.fire(event);
            }
            for (const ContactEvent &event : ended)
                owner.ContactEnd.fire(event);
        }

        struct Muscles {
            MuscleRig rig;
            std::vector<std::uint64_t> bodies;                             // by bone
            std::vector<std::pair<std::uint64_t, std::uint64_t>> motors;   // by joint
            std::vector<std::uint8_t> asked;                               // joints that were active
            bool enabled{true};
        };
        std::map<std::uint64_t, Muscles> figures;
        std::uint64_t nextFigure{1};
        std::vector<Muscles *> tickFigures;

        void driveMotor(const std::uint64_t id, const MuscleJoint::Command &command) {
            if (const auto found = constraintEntries.find(id); found != constraintEntries.end())
                static_cast<MotorConstraint *>(found->second.instance)->drive(command.stiffness, command.damping, command.target);
        }
        void relax(const Muscles &figure, const std::size_t joint) {
            driveMotor(figure.motors[joint].first, {});
            driveMotor(figure.motors[joint].second, {});
        }

        void driveMuscles() {
            tickFigures.clear();
            for (auto &[id, figure] : figures) {
                if (!figure.enabled) continue;
                MuscleRig &rig = figure.rig;
                figure.asked.resize(rig.joints.size());
                bool whole = true;
                for (std::size_t bone = 0; bone < figure.bodies.size(); ++bone) {
                    const auto found = entries.find(figure.bodies[bone]);
                    if (found == entries.end()) {
                        whole = false;
                        // It weighs nothing any more on what carried it.
                        if (std::exchange(figure.bodies[bone], 0) != 0)
                            for (MuscleJoint &joint : rig.joints) std::erase(joint.carried, static_cast<std::uint32_t>(bone));
                        continue;
                    }
                    RigidBody &body = found->second.body;
                    rig.bones[bone].rotation = body.worldPose.rotation;
                    rig.bones[bone].position = body.worldPose.position;
                    rig.bones[bone].dynamic = body.mode == BodyMode::Dynamic;
                    if (rig.bones[bone].dynamic && rig.bones[bone].spinHold > 0.0)
                        body.angularVelocity = drawnSpin(rig.bones[bone], body.angularVelocity, settings.fixedTimeStep);
                    // A figure holding itself up is not at rest.
                    body.sleeping = false;
                    body.sleepTime = 0.0f;
                }
                for (std::size_t at = 0; at < rig.joints.size(); ++at) {
                    MuscleJoint &joint = rig.joints[at];
                    figure.asked[at] = joint.active;
                    if ((!whole && (figure.bodies[joint.parent] == 0 || figure.bodies[joint.child] == 0)) ||
                        !constraintEntries.contains(figure.motors[at].first) || !constraintEntries.contains(figure.motors[at].second))
                        joint.active = false;
                }
                tickFigures.push_back(&figure);
            }
            workers->parallelFor(tickFigures.size(), [this](const std::size_t begin, const std::size_t end) {
                for (std::size_t index = begin; index < end; ++index)
                    solveMuscles(tickFigures[index]->rig, settings.gravity);
            });
            for (Muscles *figure : tickFigures)
                for (std::size_t at = 0; at < figure->rig.joints.size(); ++at) {
                    MuscleJoint &joint = figure->rig.joints[at];
                    if (joint.active) {
                        driveMotor(figure->motors[at].first, joint.muscle);
                        driveMotor(figure->motors[at].second, joint.zone);
                    } else if (figure->asked[at] != 0) {
                        relax(*figure, at); // part of it is gone: what is left does not pull on
                    }
                    joint.active = figure->asked[at] != 0;
                }
        }

        void tick() {
            if (ticking)
                throw std::logic_error("simulation cannot be stepped recursively");
            struct TickGuard {
                bool &active;
                explicit TickGuard(bool &value) : active{value} { active = true; }
                ~TickGuard() { active = false; }
            } guard{ticking};
            const auto now = [] { return std::chrono::steady_clock::now(); };
            const auto ms = [](auto from, auto to) { return std::chrono::duration<double, std::milli>(to - from).count(); };
            const auto scriptsStart = now();
            owner.PreSimulation.fire(settings.fixedTimeStep);
            dirtyContactLinks();
            flushWakes();
            tickContacts.clear();
            const auto musclesStart = now();
            costs.before += ms(scriptsStart, musclesStart);
            // A crowd's tick is dozens of short jobs one after another.
            std::optional<detail::AwakeWorkers> awake{std::in_place, *workers, constraintEntries.size() >= 64};
            driveMuscles();
            const auto tickStart = now();
            costs.muscles += ms(musclesStart, tickStart);
            detail::SolverDiagnostics solverDiagnostics;
            diagnostics = {};
            diagnostics.bodies = entries.size();
            // Stable ID order makes the solver independent of unordered-map iteration order.
            std::vector<std::uint64_t> &order = tickOrder;
            if (orderDirty) {
                order.clear();
                order.reserve(entries.size());
                for (const auto &[id, entry] : entries)
                    order.push_back(id);
                std::sort(order.begin(), order.end());
                orderDirty = false;
            }

            std::vector<detail::SolverBody> &solverBodies = tickSolverBodies;
            solverBodies.clear();
            solverBodies.reserve(order.size() + 1);
            for (std::uint64_t id : order) {
                Entry &entry = entries.at(id);
                entry.tickedFrom = entry.body.worldPose;
                solverBodies.push_back({&entry.body});
            }
            layTerrain(order);
            if (!terrainBody.colliders.empty())
                solverBodies.push_back({&terrainBody});
            for (std::uint64_t id : order) {
                Entry &entry = entries.at(id);
                if (entry.body.mode != BodyMode::Kinematic)
                    continue;
                entry.body.linearVelocity = glm::vec3{0.0f};
                entry.body.angularVelocity = glm::vec3{0.0f};
                entry.kinematicStep.reset();
                if (!entry.kinematicTarget)
                    continue;
                if (entry.kinematicTicks > 1) {
                    // An even share of what is left, at one speed all the way.
                    const float share = 1.0f / static_cast<float>(entry.kinematicTicks);
                    const PFrame &from = entry.body.worldPose, &to = *entry.kinematicTarget;
                    entry.kinematicStep = PFrame{glm::mix(from.position, to.position, share),
                                                 glm::normalize(glm::slerp(from.rotation, to.rotation, share))};
                    --entry.kinematicTicks;
                } else {
                    entry.kinematicStep = *entry.kinematicTarget;
                    entry.kinematicTarget.reset();
                }
                const PFrame &target = *entry.kinematicStep;
                const glm::vec3 currentCenter = entry.body.worldPose.transformPoint(entry.body.massProperties.center);
                const glm::vec3 targetCenter = target.transformPoint(entry.body.massProperties.center);
                entry.body.linearVelocity = (targetCenter - currentCenter) / settings.fixedTimeStep;
                glm::quat delta = target.rotation * glm::conjugate(entry.body.worldPose.rotation);
                if (delta.w < 0.0f)
                    delta = -delta;
                const float vectorLength = glm::length(glm::vec3{delta.x, delta.y, delta.z});
                if (vectorLength > 1e-6f) {
                    const float angle = 2.0f * std::atan2(vectorLength, delta.w);
                    entry.body.angularVelocity = glm::vec3{delta.x, delta.y, delta.z} *
                                                 (angle / (vectorLength * settings.fixedTimeStep));
                }
            }
            if (!retiredBodies.empty()) {
                for (const detail::SolverBody &entry : solverBodies)
                    std::erase_if(entry.body->grips, [this](const Grip &grip) { return retiredBodies.contains(grip.other); });
                retiredBodies.clear();
            }
            const float deltaTime = settings.fixedTimeStep / static_cast<float>(settings.substeps);
            // Solver snapshots are used during the substeps only. Instance callbacks
            // are delivered later, so destroying an endpoint cannot invalidate a pass.
            std::vector<std::pair<std::uint64_t, detail::SolverConstraint>> &snapshots = tickSnapshots;
            snapshots.clear();
            snapshots.reserve(constraintEntries.size());
            ++snapshotTick;
            tickOwners.clear();
            tickPlaces.clear();
            tickJointPlaces.clear();
            for (auto &[id, entry] : constraintEntries)
                snapshotConstraint(id, entry);
            placeAttachments();
            diagnostics.activeConstraints = snapshots.size();
            std::vector<detail::SolverConstraint *> &constraints = tickConstraints;
            constraints.clear();
            constraints.reserve(snapshots.size());
            for (auto &[id, joint] : snapshots) {
                (void)id;
                constraints.push_back(&joint);
            }
            // Motion reaches every sleeping dynamic body connected to it by joints.
            wakeFrontier.clear();
            for (const detail::SolverConstraint *joint : constraints)
                wakeFrontier.link(*joint->a, *joint->b);
            wakeFrontier.spread();
            // Terrain patches follow the bodies, so a tick with ground is never clean.
            if (!terrainBody.colliders.empty() || orderDirty) ++staticEpoch;
            substepCache.epoch = staticEpoch;
            substepCache.beginTick();
            const std::uint64_t rebuildsBefore = substepCache.staticRebuilds;
            const auto substepsStart = now();
            costs.setup += ms(tickStart, substepsStart);
            for (unsigned index = 0; index < settings.substeps; ++index) {
                detail::simulateSubstep(solverBodies, settings.gravity, deltaTime,
                                        settings.solverIterations, contactCache, solverDiagnostics, constraints,
                                        *workers, settings.useSimd, substepCache);
                // A substep's cached impulse is the net impulse it applied
                // (warm start plus corrections), so the tick's total is their sum.
                for (const detail::Contact &contact : contactCache) {
                    if (contact.normalImpulse <= 0.0f) continue;
                    TickContact &total = tickContacts[{contact.a, contact.b}];
                    total.impulse += contact.normalImpulse;
                    total.weightedPoint += contact.point * contact.normalImpulse;
                    total.weightedNormal += contact.normal * contact.normalImpulse;
                }
                // sqrt and acos are monotone, so the maxima over joints equal the
                // function of the extreme squared distance or smallest scalar.
                float maxAnchorSquared = 0.0f;
                float minRigidScalar = 1.0f;
                for (auto &[id, joint] : snapshots) {
                    (void)id;
                    if (settings.measureJoints && joint.kind == ConstraintKind::Motor && !joint.broken) {
                        diagnostics.motorLinearSolves += joint.drivesSolved & 1;
                        diagnostics.motorAngularSolves += (joint.drivesSolved >> 1) & 1;
                    }
                    if (!joint.broken) {
                        // Sum each substep's net impulses and normalize by the fixed
                        // tick. This keeps a single impact comparable across substep
                        // counts while measuring sustained loads in N and N m.
                        joint.accumulatedLinearImpulse += glm::length(joint.linearImpulse);
                        joint.accumulatedAngularImpulse += glm::length(joint.angularImpulse);
                        if (joint.accumulatedLinearImpulse > joint.breakForce * settings.fixedTimeStep ||
                            joint.accumulatedAngularImpulse > joint.breakTorque * settings.fixedTimeStep) {
                            joint.broken = true;
                            if (!joint.collideConnected) substepCache.filtersDirty = true;
                        }
                    }
                    if (!settings.measureJoints) continue;
                    // Collision-only springs have no anchor or angular error.
                    if (joint.kind == ConstraintKind::Spring && joint.stiffness == 0.0f && joint.damping == 0.0f) continue;
                    const PFrame a = compose(joint.a->worldPose, joint.localA);
                    const PFrame b = compose(joint.b->worldPose, joint.localB);
                    glm::vec3 translationError = b.position - a.position;
                    if (joint.kind == ConstraintKind::Motor)
                        translationError -= a.rotation * joint.target.position;
                    if (joint.kind == ConstraintKind::Prismatic) {
                        const glm::vec3 axis = a.rotation * glm::vec3{1, 0, 0};
                        const float alongAxis = glm::dot(translationError, axis);
                        translationError -= alongAxis * axis;
                        if (joint.limitsEnabled)
                            translationError += axis * (alongAxis - glm::clamp(alongAxis, joint.lowerLimit, joint.upperLimit));
                    }
                    // A spring with no stiffness constrains nothing (scripts use
                    // one as a collision filter), so it has no error to report.
                    if (joint.kind == ConstraintKind::Spring) {
                        const float springError = joint.stiffness > 0.0f
                            ? std::abs(glm::length(translationError) - joint.restLength) : 0.0f;
                        diagnostics.maxAnchorError = std::max(diagnostics.maxAnchorError, springError);
                    } else {
                        maxAnchorSquared = std::max(maxAnchorSquared, glm::dot(translationError, translationError));
                    }
                    const glm::quat targetRotation = joint.kind == ConstraintKind::Motor
                        ? a.rotation * joint.target.rotation : a.rotation;
                    glm::quat relative = glm::normalize(glm::conjugate(targetRotation) * b.rotation);
                    if (relative.w < 0.0f) relative = -relative;
                    float angularError = 0.0f;
                    if (joint.kind == ConstraintKind::Weld || joint.kind == ConstraintKind::Prismatic ||
                        joint.kind == ConstraintKind::Motor) {
                        minRigidScalar = std::min(minRigidScalar, glm::clamp(relative.w, 0.0f, 1.0f));
                    } else if (joint.kind == ConstraintKind::Hinge ||
                               (joint.kind == ConstraintKind::BallSocket && joint.limitsEnabled)) {
                        const glm::vec3 axisB = relative * glm::vec3{1, 0, 0};
                        const float swing = std::acos(glm::clamp(axisB.x, -1.0f, 1.0f));
                        angularError = joint.kind == ConstraintKind::Hinge ? swing
                            : std::max(0.0f, swing - joint.maxSwing);
                        if (joint.limitsEnabled) {
                            const float twist = 2.0f * std::atan2(relative.x, relative.w);
                            angularError = std::max(angularError, std::abs(twist -
                                glm::clamp(twist, joint.lowerLimit, joint.upperLimit)));
                        }
                    }
                    diagnostics.maxAngularError = std::max(diagnostics.maxAngularError, angularError);
                    diagnostics.maxConstraintForce = std::max(diagnostics.maxConstraintForce,
                                                               joint.accumulatedLinearImpulse / settings.fixedTimeStep);
                    diagnostics.maxConstraintTorque = std::max(diagnostics.maxConstraintTorque,
                                                                joint.accumulatedAngularImpulse / settings.fixedTimeStep);
                }
                diagnostics.maxAnchorError = std::max(diagnostics.maxAnchorError, std::sqrt(maxAnchorSquared));
                diagnostics.maxAngularError = std::max(diagnostics.maxAngularError,
                                                       2.0f * std::acos(minRigidScalar));
            }
            const auto substepsEnd = now();
            costs.collision += solverDiagnostics.collisionMilliseconds;
            costs.solver += solverDiagnostics.solverMilliseconds;
            costs.between += ms(substepsStart, substepsEnd) - solverDiagnostics.collisionMilliseconds -
                             solverDiagnostics.solverMilliseconds;
            detail::updateSleeping(solverBodies, contactCache, constraints, settings.gravity, settings.fixedTimeStep);
            dirtyContactLinks();
            // Poses are final: query boxes refresh before any callback can read them.
            moverBoxesDirty = true;

            // Writeback callbacks may reconfigure a joint before its break is delivered.

            std::map<std::uint64_t, std::uint64_t> breakRevisions;
            for (const auto &[id, joint] : snapshots)
                if (joint.broken) breakRevisions.emplace(id, constraintEntries.at(id).revision);

            // Write parents before children so each local pose is calculated against
            // its parent's final world pose, regardless of body creation order.
            // Keep ID order intact for the next tick and for contact events.
            // Sort compact keys so comparisons need no body table lookups.
            awake.reset();
            writeback.clear();
            writeback.reserve(order.size());
            for (std::uint64_t id : order)
                writeback.emplace_back(treeDepth(*entries.at(id).instance), id);
            std::sort(writeback.begin(), writeback.end());
            for (const auto &[depth, id] : writeback) {
                const auto found = entries.find(id);
                if (found == entries.end())
                    continue;
                Entry &entry = found->second;
                entry.body.force = glm::vec3{0.0f};
                entry.body.torque = glm::vec3{0.0f};
                if (entry.body.mode == BodyMode::Static)
                    continue;
                if (entry.body.mode == BodyMode::Kinematic) {
                    if (!entry.kinematicStep)
                        continue;
                    entry.body.worldPose = *entry.kinematicStep;
                    entry.kinematicStep.reset();
                    moverBoxesDirty = true;
                }
                entry.tickedTo = entry.body.worldPose;
                const PFrame local = localFrameForWorldPose(*entry.instance, entry.body.worldPose);
                writing = id;
                entry.instance->setLocalPFrame(local);
                writing = 0;
            }
            // Break notifications run after solving and writeback. Each lookup is
            // repeated because an earlier listener may destroy another constraint.
            for (const auto &[id, joint] : snapshots) {
                if (!joint.broken) continue;
                ++diagnostics.brokenConstraints;
                const auto found = constraintEntries.find(id);
                if (found == constraintEntries.end() || found->second.revision != breakRevisions.at(id)) continue;
                Constraint *instance = found->second.instance;
                instance->setEnabled(false);
                if (constraintEntries.contains(id)) instance->Broken.fire();
            }
            // The pass runs its own narrowphase: skip it while nobody listens.
            if (owner.ContactBegin.hasListeners() || owner.ContactPersist.hasListeners() ||
                owner.ContactEnd.hasListeners()) {
                // Event callbacks during transform propagation may have removed bodies.
                if (orderDirty)
                    std::erase_if(order, [this](std::uint64_t id) { return !entries.contains(id); });
                // Rebuild filtering from live Instances: writeback and Broken listeners
                // may have reconfigured, removed, or replaced a constraint.
                std::set<std::pair<std::uint64_t, std::uint64_t>> suppressed;
                for (const auto &[id, entry] : constraintEntries) {
                    (void)id;
                    const Constraint &joint = *entry.instance;
                    if (!joint.enabled() || joint.collideConnected()) continue;
                    const auto a = attachmentBody(joint.attachmentA());
                    const auto b = attachmentBody(joint.attachmentB());
                    if (a && b && a != b) suppressed.emplace(std::min(a, b), std::max(a, b));
                }
                dispatchContactEvents(order, suppressed);
            } else {
                activeContacts.clear();
            }
            diagnostics.staticRebuilds = substepCache.staticRebuilds - rebuildsBefore;
            diagnostics.islands = solverDiagnostics.islands;
            diagnostics.candidatePairs = solverDiagnostics.candidatePairs;
            diagnostics.contactPoints = solverDiagnostics.contactPoints;
            diagnostics.maxPenetration = solverDiagnostics.maxPenetration;
            diagnostics.collisionMilliseconds = solverDiagnostics.collisionMilliseconds;
            diagnostics.solverMilliseconds = solverDiagnostics.solverMilliseconds;
            diagnostics.simulationMilliseconds = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - tickStart).count();
            const auto finished = now();
            costs.writeback += ms(substepsEnd, finished);
            owner.PostSimulation.fire(settings.fixedTimeStep);
            costs.after += ms(finished, now());
        }

        Simulation &owner;
        World &world;
        // Ground surfaces (terrain) and the static body carrying their
        // per-tick contact patches (layTerrain).
        std::vector<const HeightFieldSource *> heightFields;
        RigidBody terrainBody;
        SimulationSettings settings;
        SimulationDiagnostics diagnostics;
        SimulationCosts costs;
        std::unique_ptr<detail::Workers> workers;
        float accumulator{};
        float timeScale{1.0f};
        std::uint64_t ticksRun{};
        double timeDropped{};
        struct TickContact {
            float impulse{};
            glm::vec3 weightedPoint{};
            glm::vec3 weightedNormal{};
        };
        std::map<std::pair<const RigidBody *, const RigidBody *>, TickContact> tickContacts;
        // Solver setup scratch, reused every tick so the steady-state step (an
        // unchanged set of bodies and constraints) allocates nothing: cleared
        // and refilled, keeping their capacity between ticks.
        bool orderDirty{true};
        std::vector<std::uint64_t> tickOrder;
        std::vector<std::pair<std::size_t, std::uint64_t>> writeback;
        detail::SubstepCache substepCache;
        std::vector<detail::SolverBody> tickSolverBodies;
        std::vector<std::pair<std::uint64_t, detail::SolverConstraint>> tickSnapshots;
        struct AttachmentPlace {
            Attachment *attachment;
            AttachmentEntry *entry;
            Entry *owner;
        };
        struct JointPlace {
            std::size_t snapshot;
            const AttachmentEntry *a, *b;
        };
        std::vector<Entry *> tickOwners;
        std::vector<AttachmentPlace> tickPlaces;
        std::vector<JointPlace> tickJointPlaces;
        std::vector<detail::SolverConstraint *> tickConstraints;
        detail::WakeFrontier wakeFrontier;
        bool ticking{};
        std::uint64_t nextId{1};
        std::uint64_t nextConstraintId{1};
        std::uint64_t writing{};
        std::map<std::uint64_t, ConstraintEntry> constraintEntries;
        std::unordered_map<Constraint *, std::uint64_t> constraintIds;
        std::unordered_map<Attachment *, AttachmentEntry> attachments;
        std::unordered_map<PhysicalInstance *, std::uint64_t> ids;
        std::unordered_map<Instance *, std::uint64_t> instanceIds;
        std::unordered_map<std::uint64_t, Entry> entries;
        // RigidBody address -> handle, kept with entries so reads need no whole-world map.
        std::unordered_map<const RigidBody *, std::uint64_t> bodyHandles;
        // Addresses of bodies removed since the last solve.
        std::unordered_set<const RigidBody *> retiredBodies;
        // Spatial index for ray and sphere queries. Fighters cast many short
        // rays (feet, ground, gaps) every tick; testing every collider in a
        // world of thousands of static props made each ray O(bodies). Static
        // colliders live in an xz grid rebuilt lazily when any static body
        // (or the set of bodies) changes; moving bodies and oversize statics
        // are tested every query. The answer is the minimum over (distance,
        // body id), so the order bodies are visited in does not matter. Within one
        // body it does: the last child at the least distance is the hit.
        struct QueryItem { const Entry *entry; std::uint64_t id; std::size_t collider; };
        // One mover collider with the box its exact query results can lie in.
        // Unbounded children (uncertified hulls, non-finite boxes) are always visited.
        struct MoverChild {
            QueryItem item;
            detail::Aabb box;
            bool bounded{false};
        };
        // Bodies whose colliders all share one nonzero collision group (a figure's own
        // parts), or a single body otherwise, with the union of their boxes. A body is
        // never split: of its children at equal distance the last one visited is the
        // hit, so they must come in authored order. A spatial bound only; every
        // candidate still passes matchesFilter and the exact query.
        struct MoverGroup {
            detail::Aabb box;
            bool bounded{false};
            std::vector<MoverChild> children; // ascending (body id, collider index)
        };
        struct QueryGrid {
            std::uint64_t version{0};
            std::vector<QueryItem> gridded;
            std::vector<QueryItem> loose;
            std::vector<MoverGroup> movers;
            std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> cells;
            std::vector<std::uint32_t> stamp;
            std::uint32_t pass{0};
        };
        static constexpr float kQueryCell = 8.0f;
        std::uint64_t queryVersion{1};
        // Bumped by anything that can change a static body's bounds or the solver body list;
        // while it is unchanged the solver reuses its static boxes and broadphase.
        std::uint64_t staticEpoch{1};
        // Statics a script keeps moving (anchored parts posed each frame):
        // indexed with the movers, so moving them never forces a rebuild.
        std::unordered_set<std::uint64_t> movedStatics;
        // Set whenever any mover pose may have changed since the boxes were
        // last refreshed: external pose edits, the end of the substeps and
        // kinematic snaps. A query refreshes the boxes once before reading.
        mutable bool moverBoxesDirty{true};
        // A body was posed from outside the solver. Every move of a static changes the
        // solver's static boxes; only its first one changes which query index it is in.
        void poseEdited(const std::uint64_t id, const RigidBody &body) {
            // With no colliders (a hidden rig that is only posed) it is in neither.
            if (body.colliders.empty()) return;
            moverBoxesDirty = true;
            if (body.mode != BodyMode::Static) return;
            ++staticEpoch;
            if (movedStatics.insert(id).second) ++queryVersion;
        }
        mutable QueryGrid queryGrid;

        static std::uint64_t cellKey(const int x, const int z) {
            return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) |
                   static_cast<std::uint32_t>(z);
        }

        // World box that contains every point an exact ray or sphere-sweep
        // result against this collider can occupy.
        static bool queryBox(const Entry &entry, const std::size_t index, detail::Aabb &out) {
            const Collider &collider = entry.body.colliders[index];
            if (std::holds_alternative<Shapes::ConvexHull>(collider.geometry)) {
                const detail::CookedHull *cooked = index < entry.cooked.size() ? entry.cooked[index].get() : nullptr;
                if (cooked == nullptr) return false;
                if (!cooked->raysReady) detail::ensureFaces(*const_cast<detail::CookedHull *>(cooked));
                if (!cooked->raysReady || !cooked->rayBoundCertified || !cooked->sweepBoundCertified) return false;
                const glm::vec3 low = glm::min(cooked->rayBoundMin, cooked->sweepBoundMin);
                const glm::vec3 high = glm::max(cooked->rayBoundMax, cooked->sweepBoundMax);
                const PFrame pose = compose(entry.body.worldPose, collider.localPose);
                glm::vec3 minimum{std::numeric_limits<float>::infinity()};
                glm::vec3 maximum{-std::numeric_limits<float>::infinity()};
                for (int corner = 0; corner < 8; ++corner) {
                    const glm::vec3 point = pose.transformPoint({(corner & 1) ? high.x : low.x,
                                                                 (corner & 2) ? high.y : low.y,
                                                                 (corner & 4) ? high.z : low.z});
                    minimum = glm::min(minimum, point);
                    maximum = glm::max(maximum, point);
                }
                const float magnitude = std::max({std::abs(minimum.x), std::abs(minimum.y), std::abs(minimum.z),
                                                  std::abs(maximum.x), std::abs(maximum.y), std::abs(maximum.z)});
                // Includes the tolerance sphere sweeps add around the hull (1e-5)
                // and the float error of the pose transform.
                const float pad = 1e-4f + 8e-7f * magnitude;
                out = {minimum - glm::vec3{pad}, maximum + glm::vec3{pad}};
                return finite(out.minimum) && finite(out.maximum);
            }
            const detail::Aabb box = detail::bounds(collider, entry.body.worldPose);
            if (!finite(box.minimum) || !finite(box.maximum)) return false;
            const float magnitude = std::max({std::abs(box.minimum.x), std::abs(box.minimum.y), std::abs(box.minimum.z),
                                              std::abs(box.maximum.x), std::abs(box.maximum.y), std::abs(box.maximum.z)});
            const float pad = 1e-4f + 8e-7f * magnitude;
            out = {box.minimum - glm::vec3{pad}, box.maximum + glm::vec3{pad}};
            return true;
        }

        void refreshMoverBoxes(QueryGrid &g) const {
            for (MoverGroup &group : g.movers) {
                group.bounded = true;
                glm::vec3 minimum{std::numeric_limits<float>::infinity()};
                glm::vec3 maximum{-std::numeric_limits<float>::infinity()};
                for (MoverChild &child : group.children) {
                    child.bounded = queryBox(*child.item.entry, child.item.collider, child.box);
                    if (child.bounded) {
                        minimum = glm::min(minimum, child.box.minimum);
                        maximum = glm::max(maximum, child.box.maximum);
                    } else {
                        group.bounded = false;
                    }
                }
                group.box = {minimum, maximum};
            }
            moverBoxesDirty = false;
        }

        const QueryGrid &grid() const {
            QueryGrid &g = queryGrid;
            if (g.version != queryVersion) {
                g.version = queryVersion;
                g.gridded.clear();
                g.loose.clear();
                g.movers.clear();
                g.cells.clear();
                std::map<std::uint32_t, std::size_t> byGroup; // nonzero group -> index in g.movers
                // Ascending body id, so each mover group lists its children in
                // body then collider order whatever order the table iterates in.
                std::vector<std::pair<std::uint64_t, const Entry *>> ordered;
                ordered.reserve(entries.size());
                for (const auto &[id, entry] : entries) ordered.emplace_back(id, &entry);
                std::sort(ordered.begin(), ordered.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
                for (const auto &[id, entryPointer] : ordered) {
                    const Entry &entry = *entryPointer;
                    const auto &colliders = entry.body.colliders;
                    if (colliders.empty()) continue;
                    if (entry.body.mode != BodyMode::Static || movedStatics.contains(id)) {
                        const std::uint32_t groupId = colliders.front().filter.group;
                        const bool shared = groupId != 0 && std::ranges::all_of(colliders, [groupId](const Collider &collider) {
                            return collider.filter.group == groupId;
                        });
                        std::size_t slot = g.movers.size();
                        if (shared) slot = byGroup.try_emplace(groupId, slot).first->second;
                        if (slot == g.movers.size()) g.movers.emplace_back();
                        for (std::size_t index = 0; index < colliders.size(); ++index)
                            g.movers[slot].children.push_back({{&entry, id, index}, {}, false});
                        continue;
                    }
                    for (std::size_t index = 0; index < colliders.size(); ++index) {
                        const QueryItem item{&entry, id, index};
                        const detail::Aabb box = detail::bounds(entry.body.colliders[index], entry.body.worldPose);
                        if (!finite(box.minimum) || !finite(box.maximum)) {
                            g.loose.push_back(item);
                            continue;
                        }
                        const int x0 = static_cast<int>(std::floor(box.minimum.x / kQueryCell));
                        const int x1 = static_cast<int>(std::floor(box.maximum.x / kQueryCell));
                        const int z0 = static_cast<int>(std::floor(box.minimum.z / kQueryCell));
                        const int z1 = static_cast<int>(std::floor(box.maximum.z / kQueryCell));
                        if (static_cast<long long>(x1 - x0 + 1) * (z1 - z0 + 1) > 64) {
                            g.loose.push_back(item);
                            continue;
                        }
                        const auto gridSlot = static_cast<std::uint32_t>(g.gridded.size());
                        g.gridded.push_back(item);
                        for (int x = x0; x <= x1; ++x)
                            for (int z = z0; z <= z1; ++z)
                                g.cells[cellKey(x, z)].push_back(gridSlot);
                    }
                }
                g.stamp.assign(g.gridded.size(), 0);
                g.pass = 0;
                moverBoxesDirty = true;
            }
            if (moverBoxesDirty)
                refreshMoverBoxes(g);
            return g;
        }

        // Calls visit(id, entry, colliderIndex) for every collider that may
        // touch the swept box [lo, hi] (each at most once), or for every
        // collider when the box spans too many cells to be worth it.
        template <typename Visit>
        void forCandidates(const glm::vec3 lo, const glm::vec3 hi, Visit &&visit) const {
            forLooseCandidates(lo, hi, visit);
            forStaticCandidates(lo, hi, visit);
        }

        // Oversize or unbounded statics, then the moving index.
        template <typename Visit>
        void forLooseCandidates(const glm::vec3 lo, const glm::vec3 hi, Visit &&visit) const {
            const QueryGrid &g = grid();
            for (const QueryItem &item : g.loose)
                visit(item.id, *item.entry, item.collider);
            const bool finiteBox = finite(lo) && finite(hi);
            for (const MoverGroup &group : g.movers) {
                if (finiteBox && group.bounded &&
                    (group.box.maximum.x < lo.x || group.box.minimum.x > hi.x ||
                     group.box.maximum.y < lo.y || group.box.minimum.y > hi.y ||
                     group.box.maximum.z < lo.z || group.box.minimum.z > hi.z))
                    continue;
                for (const MoverChild &child : group.children) {
                    if (finiteBox && child.bounded &&
                        (child.box.maximum.x < lo.x || child.box.minimum.x > hi.x ||
                         child.box.maximum.y < lo.y || child.box.minimum.y > hi.y ||
                         child.box.maximum.z < lo.z || child.box.minimum.z > hi.z))
                        continue;
                    visit(child.item.id, *child.item.entry, child.item.collider);
                }
            }
        }

        // The static grid cells overlapping the box, in cell order.
        template <typename Visit>
        void forStaticCandidates(const glm::vec3 lo, const glm::vec3 hi, Visit &&visit) const {
            const QueryGrid &g = grid();
            const int x0 = static_cast<int>(std::floor(lo.x / kQueryCell));
            const int x1 = static_cast<int>(std::floor(hi.x / kQueryCell));
            const int z0 = static_cast<int>(std::floor(lo.z / kQueryCell));
            const int z1 = static_cast<int>(std::floor(hi.z / kQueryCell));
            if (!finite(lo) || !finite(hi) || static_cast<long long>(x1 - x0 + 1) * (z1 - z0 + 1) > 256) {
                for (const QueryItem &item : g.gridded)
                    visit(item.id, *item.entry, item.collider);
                return;
            }
            QueryGrid &m = queryGrid;
            if (++m.pass == 0) {
                std::fill(m.stamp.begin(), m.stamp.end(), 0u);
                m.pass = 1;
            }
            for (int x = x0; x <= x1; ++x)
                for (int z = z0; z <= z1; ++z) {
                    const auto found = g.cells.find(cellKey(x, z));
                    if (found == g.cells.end())
                        continue;
                    for (const std::uint32_t slot : found->second) {
                        if (m.stamp[slot] == m.pass)
                            continue;
                        m.stamp[slot] = m.pass;
                        const QueryItem &item = g.gridded[slot];
                        visit(item.id, *item.entry, item.collider);
                    }
                }
        }
        std::unordered_set<Instance *> movingWithinWorld;
        std::unordered_set<std::uint64_t> pendingWakes;
        detail::ContactCache contactCache;
        std::map<ContactKey, ContactEvent> activeContacts;
        Event<Instance *, Instance *>::Connection reparenting;
        Event<Instance *, Instance *>::Connection added;
        Event<Instance *, Instance *>::Connection removing;
    };

    Simulation::Simulation(World &world, SimulationSettings settings)
        : impl_{std::make_unique<Impl>(*this, world, settings)} {
        if (std::getenv("YORK_PHYSICS_SUBSTEPS"))
            setSettings(impl_->settings);
    }

    Simulation::~Simulation() = default;

    const SimulationSettings &Simulation::settings() const noexcept {
        return impl_->settings;
    }

    const SimulationDiagnostics &Simulation::diagnostics() const noexcept {
        return impl_->diagnostics;
    }

    void Simulation::setSettings(SimulationSettings settings) {
        // Tuning override for experiments (substeps per fixed tick).
        if (const char *env = std::getenv("YORK_PHYSICS_SUBSTEPS")) {
            const long value = std::strtol(env, nullptr, 10);
            if (value >= 1 && value <= 32) settings.substeps = static_cast<unsigned>(value);
        }
        // Everything that can reject the change runs before anything is changed.
        validateSettings(settings);
        const SolverOptions options = Impl::requestedExperiments(settings);
        if (settings.workerCount != impl_->settings.workerCount)
            impl_->workers = std::make_unique<detail::Workers>(settings.workerCount);
        impl_->settings = settings;
        impl_->selectExperiments(options);
        for (auto &[id, entry] : impl_->entries) {
            entry.body.sleeping = false;
            entry.body.sleepTime = 0.0f;
        }
        impl_->contactCache.clear();
        impl_->dirtyWakeLinks();
        impl_->accumulator = std::min(impl_->accumulator, settings.fixedTimeStep);
    }

    void Simulation::setGravity(const glm::vec3 gravity) {
        if (!finite(gravity))
            throw std::invalid_argument("invalid gravity");
        if (impl_->settings.gravity == gravity)
            return;
        impl_->settings.gravity = gravity;
        for (auto &[id, entry] : impl_->entries) {
            entry.body.sleeping = false;
            entry.body.sleepTime = 0.0f;
        }
    }

    glm::vec3 Simulation::gravity() const noexcept {
        return impl_->settings.gravity;
    }

    void Simulation::advance(float deltaSeconds) {
        if (impl_->ticking)
            throw std::logic_error("simulation cannot be advanced recursively");
        if (!std::isfinite(deltaSeconds) || deltaSeconds < 0.0f)
            throw std::invalid_argument("invalid frame time");
        const float maxTime = impl_->settings.fixedTimeStep *
                              static_cast<float>(impl_->settings.maxStepsPerFrame);
        const float owed = impl_->accumulator + deltaSeconds * impl_->timeScale;
        impl_->accumulator = std::min(owed, maxTime);
        impl_->timeDropped += owed - impl_->accumulator;
        const float budget = impl_->settings.frameBudgetSeconds;
        const auto started = std::chrono::steady_clock::now();
        while (impl_->accumulator >= impl_->settings.fixedTimeStep) {
            impl_->tick();
            ++impl_->ticksRun;
            impl_->accumulator -= impl_->settings.fixedTimeStep;
            if (budget > 0.0f &&
                std::chrono::duration<float>(std::chrono::steady_clock::now() - started).count() > budget) {
                // Out of time: keep at most one tick owed so the next frame
                // does not inherit the whole backlog.
                const float kept = std::min(impl_->accumulator, impl_->settings.fixedTimeStep);
                impl_->timeDropped += impl_->accumulator - kept;
                impl_->accumulator = kept;
                break;
            }
        }
    }

    void Simulation::step() {
        impl_->tick();
    }

    std::uint64_t Simulation::ticksRun() const noexcept { return impl_->ticksRun; }
    double Simulation::timeDropped() const noexcept { return impl_->timeDropped; }

    MusclesHandle Simulation::addMuscles(MuscleRig rig, const std::span<PhysicalInstance *const> parts,
                                         const std::span<const std::pair<MotorConstraint *, MotorConstraint *>> motors) {
        if (parts.size() != rig.bones.size() || motors.size() != rig.joints.size())
            throw std::invalid_argument("muscles need a part for every bone and two motors for every joint");
        for (const MuscleBone &bone : rig.bones)
            if (!(bone.mass > 0.0) || !(bone.inertia.x > 0.0f) || !(bone.inertia.y > 0.0f) || !(bone.inertia.z > 0.0f))
                throw std::invalid_argument("a bone needs a mass and inertia above zero");
        for (const MuscleJoint &joint : rig.joints) {
            if (joint.parent >= parts.size() || joint.child >= parts.size() || joint.parent == joint.child ||
                std::ranges::any_of(joint.carried, [&](const std::uint32_t bone) { return bone >= parts.size(); }))
                throw std::invalid_argument("a joint names a bone that is not there");
            if (!(joint.limit.lowerZone > 0.0) || !(joint.limit.upperZone > 0.0) || !(joint.limit.swingZone > 0.0))
                throw std::invalid_argument("a joint's zones need a width");
            if (!(joint.limit.strength >= 0.0) || !(joint.limit.damping >= 0.0) || !std::isfinite(joint.limit.strength) ||
                !std::isfinite(joint.limit.damping))
                throw std::invalid_argument("a joint's limit needs a strength and damping that are not negative");
        }
        Impl::Muscles figure;
        for (PhysicalInstance *part : parts) {
            const auto body = part ? bodyFor(*part) : std::nullopt;
            if (!body) throw std::invalid_argument("a bone's part is not in the World");
            figure.bodies.push_back(body->value);
        }
        for (const auto &[muscle, zone] : motors) {
            const auto a = impl_->constraintIds.find(muscle), b = impl_->constraintIds.find(zone);
            if (a == impl_->constraintIds.end() || b == impl_->constraintIds.end())
                throw std::invalid_argument("a joint's motor is not in the World");
            figure.motors.emplace_back(a->second, b->second);
        }
        figure.rig = std::move(rig);
        const std::uint64_t id = impl_->nextFigure++;
        impl_->figures.emplace(id, std::move(figure));
        return MusclesHandle{id};
    }

    void Simulation::removeMuscles(const MusclesHandle handle) noexcept { impl_->figures.erase(handle.value); }

    MuscleRig *Simulation::muscles(const MusclesHandle handle) noexcept {
        const auto found = impl_->figures.find(handle.value);
        return found == impl_->figures.end() ? nullptr : &found->second.rig;
    }

    void Simulation::setMusclesEnabled(const MusclesHandle handle, const bool enabled) {
        const auto found = impl_->figures.find(handle.value);
        if (found == impl_->figures.end()) return;
        Impl::Muscles &figure = found->second;
        // The motors would go on pulling as they were last told.
        if (figure.enabled && !enabled)
            for (std::size_t at = 0; at < figure.motors.size(); ++at)
                if (figure.rig.joints[at].active) impl_->relax(figure, at);
        figure.enabled = enabled;
    }

    const SimulationCosts &Simulation::costs() const noexcept { return impl_->costs; }

    void Simulation::showBetweenTicks() {
        const float along = std::clamp(impl_->accumulator / impl_->settings.fixedTimeStep, 0.0f, 1.0f);
        impl_->betweenTicks = true;
        impl_->showBodies([along](const Impl::Entry &entry) {
            const PFrame &now = entry.body.worldPose;
            if (now.position != entry.tickedTo.position || now.rotation != entry.tickedTo.rotation)
                return now;
            return PFrame{glm::mix(entry.tickedFrom.position, now.position, along),
                          glm::normalize(glm::slerp(entry.tickedFrom.rotation, now.rotation, along))};
        });
    }

    void Simulation::showTicked() {
        if (!impl_->betweenTicks)
            return;
        impl_->betweenTicks = false;
        impl_->showBodies([](const Impl::Entry &entry) { return entry.body.worldPose; });
    }

    void Simulation::setTimeScale(float scale) {
        if (!std::isfinite(scale) || scale < 0.0f)
            throw std::invalid_argument("time scale must be finite and non-negative");
        impl_->timeScale = scale;
    }

    float Simulation::timeScale() const noexcept {
        return impl_->timeScale;
    }

    std::vector<ContactImpulse> Simulation::contactImpulses(float minimumImpulse) const {
        const auto &handles = impl_->bodyHandles;
        std::vector<ContactImpulse> result;
        for (const auto &[pair, total] : impl_->tickContacts) {
            if (total.impulse < minimumImpulse || total.impulse <= 0.0f) continue;
            const auto a = handles.find(pair.first);
            const auto b = handles.find(pair.second);
            if (a == handles.end() || b == handles.end()) continue;
            const glm::vec3 normal = total.weightedNormal / total.impulse;
            const float length = glm::length(normal);
            result.push_back(ContactImpulse{BodyHandle{a->second}, BodyHandle{b->second},
                total.weightedPoint / total.impulse, length > 1e-6f ? normal / length : glm::vec3{0.0f, 1.0f, 0.0f},
                total.impulse});
        }
        // The table is keyed by address: put them in the order the bodies were made,
        // so that scripts see the same order on every run.
        std::sort(result.begin(), result.end(), [](const ContactImpulse &x, const ContactImpulse &y) {
            return x.a != y.a ? x.a < y.a : x.b < y.b;
        });
        return result;
    }

    std::optional<BodyHandle> Simulation::bodyFor(const PhysicalInstance &instance) const {
        const auto found = impl_->ids.find(const_cast<PhysicalInstance *>(&instance));
        return found == impl_->ids.end() ? std::nullopt :
               std::optional<BodyHandle>{BodyHandle{found->second}};
    }

    PhysicalInstance *Simulation::instance(const BodyHandle handle) const noexcept {
        const auto found = impl_->entries.find(handle.value);
        return found == impl_->entries.end() ? nullptr : found->second.instance;
    }

    const RigidBody *Simulation::body(BodyHandle handle) const noexcept {
        // Queued wakes land before anyone reads a body's sleep state.
        impl_->flushWakes();
        const auto found = impl_->entries.find(handle.value);
        return found == impl_->entries.end() ? nullptr : &found->second.body;
    }

    std::size_t Simulation::bodyCount() const noexcept {
        return impl_->entries.size();
    }

    void Simulation::setLinearVelocity(BodyHandle handle, glm::vec3 velocity) {
        if (!finite(velocity))
            throw std::invalid_argument("invalid velocity");
        RigidBody &body = impl_->require(handle);
        if (glm::dot(velocity, velocity) > 0.0f && body.sleeping)
            impl_->invalidateContacts(body, handle.value);
        body.linearVelocity = velocity;
    }

    void Simulation::setAngularVelocity(BodyHandle handle, glm::vec3 velocity) {
        if (!finite(velocity))
            throw std::invalid_argument("invalid angular velocity");
        RigidBody &body = impl_->require(handle);
        if (glm::dot(velocity, velocity) > 0.0f && body.sleeping)
            impl_->invalidateContacts(body, handle.value);
        body.angularVelocity = velocity;
    }

    void Simulation::setKinematicTarget(BodyHandle handle, PFrame target, const unsigned ticks) {
        RigidBody &body = impl_->require(handle);
        const auto &rotation = target.rotation;
        if (body.mode != BodyMode::Kinematic || ticks == 0 || !finite(target.position) ||
            !std::isfinite(rotation.w) || !std::isfinite(rotation.x) ||
            !std::isfinite(rotation.y) || !std::isfinite(rotation.z) ||
            glm::dot(rotation, rotation) <= 1e-12f)
            throw std::invalid_argument("invalid kinematic target");
        target.rotation = glm::normalize(target.rotation);
        Impl::Entry &entry = impl_->entries.at(handle.value);
        entry.kinematicTarget = target;
        entry.kinematicTicks = ticks;
    }

    std::vector<QueryHit> Simulation::overlapSphere(glm::vec3 center, float radius, QueryFilter filter) const {
        if (!finite(center) || !std::isfinite(radius) || radius <= 0.0f)
            throw std::invalid_argument("invalid overlap sphere");
        const Collider query{.geometry = Shapes::Sphere{radius}};
        const PFrame queryPose{.position = center};
        std::vector<QueryHit> hits;
        for (const auto &[id, entry] : impl_->entries) {
            for (std::size_t index = 0; index < entry.body.colliders.size(); ++index) {
                const Collider &collider = entry.body.colliders[index];
                if (!matchesFilter(collider, BodyHandle{id}, filter))
                    continue;
                // Overlaps use the exact intersector (never closest-hit pruning);
                // a hull is only skipped when it provably cannot reach the sphere.
                detail::CookedHull *cooked = index < entry.cooked.size() ? entry.cooked[index].get() : nullptr;
                if (cooked != nullptr && !cooked->raysReady) detail::ensureFaces(*cooked);
                if (!mayReach(collider, entry.body.worldPose, center, glm::vec3{0.0f}, 0.0f, radius, cooked, true))
                    continue;
                detail::ShapeContact contact;
                if (detail::intersect(query, queryPose, collider, entry.body.worldPose, contact))
                    hits.push_back({BodyHandle{id}, index, contact.point, contact.normal, 0.0f});
            }
        }
        std::sort(hits.begin(), hits.end(), [](const QueryHit &a, const QueryHit &b) {
            return a.body == b.body ? a.colliderIndex < b.colliderIndex : a.body < b.body;
        });
        return hits;
    }

    std::vector<glm::vec3> Simulation::movingBodyPositions() const {
        std::vector<glm::vec3> positions;
        for (const auto &[id, entry] : impl_->entries)
            if (entry.body.mode != BodyMode::Static)
                positions.push_back(entry.body.worldPose.position);
        return positions;
    }

    ColliderProbe Simulation::probeRegion(glm::vec3 minimum, glm::vec3 maximum, QueryFilter filter,
                                           const bool movingOnly) const {
        if (!finite(minimum) || !finite(maximum))
            throw std::invalid_argument("invalid probe region");
        filter.includeSensors = false;
        const detail::Aabb region{glm::min(minimum, maximum), glm::max(minimum, maximum)};
        ColliderProbe probe;
        for (const auto &[id, entry] : impl_->entries) {
            if (movingOnly && entry.body.mode == BodyMode::Static) continue;
            for (std::size_t index = 0; index < entry.body.colliders.size(); ++index) {
                const Collider &collider = entry.body.colliders[index];
                if (!matchesFilter(collider, BodyHandle{id}, filter)) continue;
                const detail::Aabb box = detail::bounds(collider, entry.body.worldPose);
                if (!detail::overlaps(box, region)) continue;
                probe.entries_.push_back({
                    .body = BodyHandle{id},
                    .collider = collider,
                    .pose = entry.body.worldPose,
                    .minimum = box.minimum,
                    .maximum = box.maximum,
                    .linearVelocity = entry.body.linearVelocity,
                    .angularVelocity = entry.body.angularVelocity,
                    .moving = entry.body.mode != BodyMode::Static,
                    .dynamic = entry.body.mode == BodyMode::Dynamic,
                    .centerOfMass = entry.body.worldPose.transformPoint(entry.body.massProperties.center),
                });
            }
        }
        // Entries came from a hash table. Keep a stable handle order for
        // equal penetration depths and equal-distance GPU collider slots,
        // preserving the authored order of colliders on each body.
        std::ranges::stable_sort(probe.entries_, {}, &ColliderProbe::Entry::body);
        return probe;
    }

    std::optional<ColliderProbe::Contact> ColliderProbe::deepest(glm::vec3 center, float radius) const {
        const Collider query{.geometry = Shapes::Sphere{radius}};
        const PFrame queryPose{.position = center};
        std::optional<Contact> best;
        for (const Entry &entry : entries_) {
            // Sphere against the collider's box first: nearly every pair stops here.
            const glm::vec3 nearest = glm::clamp(center, entry.minimum, entry.maximum);
            const glm::vec3 gap = center - nearest;
            if (glm::dot(gap, gap) > radius * radius) continue;
            detail::ShapeContact contact;
            if (!detail::intersect(query, queryPose, entry.collider, entry.pose, contact)) continue;
            if (best && contact.penetration <= best->depth) continue;
            glm::vec3 velocity{0.0f};
            if (entry.moving)
                velocity = entry.linearVelocity + glm::cross(entry.angularVelocity, contact.point - entry.pose.position);
            // The contact normal runs from the sphere into the solid.
            best = Contact{-contact.normal, contact.penetration, velocity, entry.body, entry.moving};
        }
        return best;
    }

    std::optional<QueryHit> Simulation::rayCast(glm::vec3 origin, glm::vec3 direction,
                                                 float maxDistance, QueryFilter filter) const {
        if (!finite(origin) || !finite(direction) || !std::isfinite(maxDistance) ||
            maxDistance < 0.0f || glm::dot(direction, direction) < 1e-12f)
            throw std::invalid_argument("invalid ray");
        direction = glm::normalize(direction);
        std::optional<QueryHit> closest;
        const glm::vec3 end = origin + direction * maxDistance;
        impl_->forCandidates(glm::min(origin, end), glm::max(origin, end),
            [&](const std::uint64_t id, const Impl::Entry &entry, const std::size_t index) {
                const Collider &collider = entry.body.colliders[index];
                if (!matchesFilter(collider, BodyHandle{id}, filter))
                    return;
                detail::CookedHull *cooked = index < entry.cooked.size() ? entry.cooked[index].get() : nullptr;
                if (cooked != nullptr && !cooked->raysReady) detail::ensureFaces(*cooked);
                if (!mayReach(collider, entry.body.worldPose, origin, direction, maxDistance, 0.0f, cooked, false))
                    return;
                const auto hit = detail::rayCastCollider(collider, entry.body.worldPose,
                                                         origin, direction, maxDistance, cooked);
                if (!hit || (closest && (hit->distance > closest->distance ||
                    (hit->distance == closest->distance && BodyHandle{id} > closest->body))))
                    return;
                closest = QueryHit{BodyHandle{id}, index, origin + direction * hit->distance,
                                   hit->normal, hit->distance};
            });
        return closest;
    }

    void Simulation::rayCastBatch(std::span<const glm::vec3> origins, glm::vec3 direction, float maxDistance,
                                  QueryFilter filter, std::span<std::optional<QueryHit>> out) const {
        if (out.size() != origins.size())
            throw std::invalid_argument("ray batch output size must match the origins");
        if (!finite(direction) || !std::isfinite(maxDistance) || maxDistance < 0.0f ||
            glm::dot(direction, direction) < 1e-12f)
            throw std::invalid_argument("invalid ray");
        for (const glm::vec3 &origin : origins)
            if (!finite(origin)) throw std::invalid_argument("invalid ray");
        for (auto &slot : out) slot.reset();
        if (origins.empty()) return;
        direction = glm::normalize(direction);
        // One gather of the loose and moving candidates for the union of every
        // segment's box; each ray then tests them with its own interval, best
        // distance and tie rule, in the order a scalar call would visit them.
        glm::vec3 lo{std::numeric_limits<float>::infinity()}, hi{-std::numeric_limits<float>::infinity()};
        for (const glm::vec3 &origin : origins) {
            const glm::vec3 end = origin + direction * maxDistance;
            lo = glm::min(lo, glm::min(origin, end));
            hi = glm::max(hi, glm::max(origin, end));
        }
        struct Candidate { std::uint64_t id; const Impl::Entry *entry; std::size_t index; };
        std::vector<Candidate> candidates;
        impl_->forLooseCandidates(lo, hi, [&](std::uint64_t id, const Impl::Entry &entry, std::size_t index) {
            candidates.push_back({id, &entry, index});
        });
        for (std::size_t slot = 0; slot < origins.size(); ++slot) {
            const glm::vec3 origin = origins[slot];
            std::optional<QueryHit> closest;
            const auto consider = [&](const std::uint64_t id, const Impl::Entry &entry, const std::size_t index) {
                const Collider &collider = entry.body.colliders[index];
                if (!matchesFilter(collider, BodyHandle{id}, filter))
                    return;
                detail::CookedHull *cooked = index < entry.cooked.size() ? entry.cooked[index].get() : nullptr;
                if (cooked != nullptr && !cooked->raysReady) detail::ensureFaces(*cooked);
                if (!mayReach(collider, entry.body.worldPose, origin, direction, maxDistance, 0.0f, cooked, false))
                    return;
                const auto hit = detail::rayCastCollider(collider, entry.body.worldPose,
                                                         origin, direction, maxDistance, cooked);
                if (!hit || (closest && (hit->distance > closest->distance ||
                    (hit->distance == closest->distance && BodyHandle{id} > closest->body))))
                    return;
                closest = QueryHit{BodyHandle{id}, index, origin + direction * hit->distance,
                                   hit->normal, hit->distance};
            };
            for (const Candidate &candidate : candidates)
                consider(candidate.id, *candidate.entry, candidate.index);
            const glm::vec3 end = origin + direction * maxDistance;
            impl_->forStaticCandidates(glm::min(origin, end), glm::max(origin, end), consider);
            out[slot] = closest;
        }
    }

    std::optional<QueryHit> Simulation::sweepSphere(glm::vec3 center, float radius, glm::vec3 direction,
                                                    float maxDistance, QueryFilter filter) const {
        if (!finite(center) || !finite(direction) || !std::isfinite(radius) || radius <= 0.0f ||
            !std::isfinite(maxDistance) || maxDistance < 0.0f || glm::dot(direction, direction) < 1e-12f)
            throw std::invalid_argument("invalid sphere sweep");
        direction = glm::normalize(direction);
        std::optional<QueryHit> closest;
        const glm::vec3 end = center + direction * maxDistance;
        const glm::vec3 pad{radius};
        impl_->forCandidates(glm::min(center, end) - pad, glm::max(center, end) + pad,
            [&](const std::uint64_t id, const Impl::Entry &entry, const std::size_t index) {
                const Collider &collider = entry.body.colliders[index];
                if (!matchesFilter(collider, BodyHandle{id}, filter))
                    return;
                detail::CookedHull *cooked = index < entry.cooked.size() ? entry.cooked[index].get() : nullptr;
                if (cooked != nullptr && !cooked->raysReady) detail::ensureFaces(*cooked);
                if (!mayReach(collider, entry.body.worldPose, center, direction, maxDistance, radius, cooked, true))
                    return;
                const auto hit = detail::sweepSphereCollider(collider, entry.body.worldPose,
                                                             center, radius, direction, maxDistance, cooked);
                if (!hit || (closest && (hit->distance > closest->distance ||
                    (hit->distance == closest->distance && BodyHandle{id} > closest->body))))
                    return;
                closest = QueryHit{BodyHandle{id}, index, center + direction * hit->distance - hit->normal * radius,
                                   hit->normal, hit->distance};
            });
        return closest;
    }

    void Simulation::applyForce(BodyHandle handle, glm::vec3 force, glm::vec3 worldPoint) {
        if (!finite(force) || !finite(worldPoint))
            throw std::invalid_argument("invalid force");
        RigidBody &body = impl_->require(handle);
        if (body.mode != BodyMode::Dynamic)
            return;
        if (glm::dot(force, force) > 0.0f && body.sleeping)
            impl_->invalidateContacts(body, handle.value);
        body.force += force;
        const glm::vec3 center = body.worldPose.transformPoint(body.massProperties.center);
        body.torque += glm::cross(worldPoint - center, force);
    }

    void Simulation::applyReactionImpulse(BodyHandle handle, glm::vec3 linear, glm::vec3 angular) {
        const auto found = impl_->entries.find(handle.value);
        if (found == impl_->entries.end() || !finite(linear) || !finite(angular))
            return;
        RigidBody &body = found->second.body;
        if (body.mode != BodyMode::Dynamic || (linear == glm::vec3{0.0f} && angular == glm::vec3{0.0f}))
            return;
        const glm::vec3 nextLinear = body.linearVelocity + body.inverseMass * linear;
        const glm::vec3 nextAngular = body.angularVelocity + worldInverseInertia(body) * angular;
        if (!finite(nextLinear) || !finite(nextAngular))
            return;
        if (body.sleeping)
            impl_->invalidateContacts(body, handle.value);
        body.linearVelocity = nextLinear;
        body.angularVelocity = nextAngular;
    }

    void Simulation::applyImpulse(BodyHandle handle, glm::vec3 impulse, glm::vec3 worldPoint) {
        if (!finite(impulse) || !finite(worldPoint))
            throw std::invalid_argument("invalid impulse");
        RigidBody &body = impl_->require(handle);
        if (body.mode != BodyMode::Dynamic)
            return;
        if (glm::dot(impulse, impulse) > 0.0f && body.sleeping)
            impl_->invalidateContacts(body, handle.value);
        body.linearVelocity += impulse * body.inverseMass;
        const glm::vec3 center = body.worldPose.transformPoint(body.massProperties.center);
        body.angularVelocity += worldInverseInertia(body) * glm::cross(worldPoint - center, impulse);
    }
}
