#include <cstdlib>
#include <cstdio>
#include "engine/physics/simulation.hxx"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <glm/gtx/quaternion.hpp>
#include <stdexcept>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "engine/core/world/world.hxx"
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

        // False only when the segment origin + direction * [0, maxDistance]
        // (direction normalized), inflated by `inflate`, cannot touch the
        // collider: a cheap bounding-sphere reject ahead of the exact query.
        bool mayReach(const Collider &collider, const PFrame &bodyPose, glm::vec3 origin, glm::vec3 direction,
                      float maxDistance, float inflate) {
            float radius = 0.0f;
            if (const auto *sphere = std::get_if<Shapes::Sphere>(&collider.geometry)) {
                radius = sphere->radius;
            } else if (const auto *box = std::get_if<Shapes::Box>(&collider.geometry)) {
                radius = 0.5f * std::sqrt(box->length * box->length + box->width * box->width + box->height * box->height);
            } else if (const auto *capsule = std::get_if<Shapes::Capsule>(&collider.geometry)) {
                radius = capsule->radius + 0.5f * capsule->height;
            } else {
                return true;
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
        };

        struct ConstraintEntry {
            Constraint *instance{};
            std::uint64_t revision{};
            std::uint64_t bodyA{};
            std::uint64_t bodyB{};
            Event<>::Connection changed;
            Event<Instance *>::Connection destroying;
        };

        struct AttachmentEntry {
            Event<PFrame, PFrame>::Connection transform;
            Event<PFrame, PFrame>::Connection localTransform;
        };

        using ContactKey = std::tuple<std::uint64_t, std::uint64_t, std::size_t, std::size_t>;

        explicit Impl(Simulation &owner, World &world, SimulationSettings settings)
            : owner{owner}, world{world}, settings{settings}, workers{std::make_unique<detail::Workers>(settings.workerCount)} {
            validateSettings(settings);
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
                        staticMoved(id->second, entry.body);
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
                        wakeConstraint(found->second);
                    });
                    entry.destroying = constraint->Destroying.connect([this, constraint](Instance *) {
                        untrack(*constraint);
                    });
                    constraintIds.emplace(constraint, id);
                    constraintEntries.emplace(id, std::move(entry));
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
                staticMoved(id, found->second.body);
                invalidateContacts(found->second.body, id);
            });
            entry.destroying = physical->Destroying.connect([this, physical](Instance *) {
                untrack(*physical);
            });
            ids.emplace(physical, id);
            instanceIds.emplace(&instance, id);
            entries.emplace(id, std::move(entry));
            orderDirty = true;
            ++queryVersion;
        }

        void invalidateContacts(RigidBody &body, std::uint64_t bodyId) {
            // A removed or edited support must wake its former contact island.
            body.sleeping = false;
            body.sleepTime = 0.0f;
            // Whoever posed it meant to: do not pull it back to where it gripped.
            body.grips.clear();
            // A posed mesh or accessory with no incident edges cannot
            // wake another body. Check the same cached endpoints the
            // graph below uses, without allocating an entire world graph.
            if (std::ranges::none_of(contactCache, [&](const auto &c) { return c.a == &body || c.b == &body; }) &&
                std::ranges::none_of(constraintEntries, [&](const auto &pair) {
                    return pair.second.bodyA == bodyId || pair.second.bodyB == bodyId;
                }))
                return;
            // Everything reachable from `body` through contacts and enabled
            // constraints, stepping only onto dynamic bodies. One adjacency
            // build and a breadth-first walk: repeating full passes until
            // nothing changed cost a pass per link of the longest chain, for
            // every body edited (a ragdoll reset edits dozens).
            std::unordered_map<const RigidBody *, std::vector<const RigidBody *>> links;
            const auto link = [&links](const RigidBody *from, const RigidBody *to) {
                if (to->mode == BodyMode::Dynamic) links[from].push_back(to);
            };
            for (const detail::Contact &contact : contactCache) {
                link(contact.a, contact.b);
                link(contact.b, contact.a);
            }
            for (const auto &[id, joint] : constraintEntries) {
                (void)id;
                if (!joint.instance->enabled()) continue;
                const auto a = entries.find(joint.bodyA);
                const auto b = entries.find(joint.bodyB);
                if (a == entries.end() || b == entries.end()) continue;
                link(&a->second.body, &b->second.body);
                link(&b->second.body, &a->second.body);
            }
            std::unordered_set<const RigidBody *> affected{&body};
            std::vector<const RigidBody *> frontier{&body};
            while (!frontier.empty()) {
                const RigidBody *next = frontier.back();
                frontier.pop_back();
                const auto found = links.find(next);
                if (found == links.end()) continue;
                for (const RigidBody *other : found->second)
                    if (affected.insert(other).second) frontier.push_back(other);
            }
            for (auto &[id, entry] : entries) {
                if (affected.contains(&entry.body)) {
                    entry.body.sleeping = false;
                    entry.body.sleepTime = 0.0f;
                }
            }
            std::erase_if(contactCache, [&body](const detail::Contact &contact) {
                return contact.a == &body || contact.b == &body;
            });
        }

        void untrack(Instance &instance) {
            if (auto *constraint = dynamic_cast<Constraint *>(&instance)) {
                const auto found = constraintIds.find(constraint);
                if (found == constraintIds.end()) return;
                ConstraintEntry &entry = constraintEntries.at(found->second);
                wakeConstraint(entry);
                entry.changed.disconnect();
                entry.destroying.disconnect();
                constraintEntries.erase(found->second);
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
            entries.erase(id);
            orderDirty = true;
            movedStatics.erase(id);
            ++queryVersion;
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
                return;
            }
            // As invalidateContacts, from every seed at once: one adjacency
            // build and one breadth-first walk.
            std::unordered_map<const RigidBody *, std::vector<const RigidBody *>> links;
            const auto link = [&links](const RigidBody *from, const RigidBody *to) {
                if (to->mode == BodyMode::Dynamic) links[from].push_back(to);
            };
            for (const detail::Contact &contact : contactCache) {
                link(contact.a, contact.b);
                link(contact.b, contact.a);
            }
            for (const auto &[id, joint] : constraintEntries) {
                (void)id;
                if (!joint.instance->enabled()) continue;
                const auto a = entries.find(joint.bodyA);
                const auto b = entries.find(joint.bodyB);
                if (a == entries.end() || b == entries.end()) continue;
                link(&a->second.body, &b->second.body);
                link(&b->second.body, &a->second.body);
            }
            std::unordered_set<const RigidBody *> affected{seeds};
            std::vector<const RigidBody *> frontier{seeds.begin(), seeds.end()};
            while (!frontier.empty()) {
                const RigidBody *next = frontier.back();
                frontier.pop_back();
                const auto found = links.find(next);
                if (found == links.end()) continue;
                for (const RigidBody *other : found->second)
                    if (affected.insert(other).second) frontier.push_back(other);
            }
            for (auto &[id, entry] : entries) {
                if (affected.contains(&entry.body)) {
                    entry.body.sleeping = false;
                    entry.body.sleepTime = 0.0f;
                }
            }
            std::erase_if(contactCache, [&seeds](const detail::Contact &contact) {
                return seeds.contains(contact.a) || seeds.contains(contact.b);
            });
        }

        void wakeConstraint(const ConstraintEntry &entry) {
            wakeBody(entry.bodyA);
            wakeBody(entry.bodyB);
            wakeBody(attachmentBody(entry.instance->attachmentA()));
            wakeBody(attachmentBody(entry.instance->attachmentB()));
        }

        void invalidateConstraintSnapshots(const Instance &changed) {
            for (auto &[id, entry] : constraintEntries) {
                (void)id;
                if (entry.instance->attachmentA() == &changed || entry.instance->attachmentB() == &changed)
                    ++entry.revision;
            }
        }

        void wakeConstraintsUsing(const Instance &attachment) {
            for (const auto &[id, entry] : constraintEntries) {
                (void)id;
                if (entry.instance->attachmentA() == &attachment || entry.instance->attachmentB() == &attachment)
                    wakeConstraint(entry);
            }
        }

        void wakeConstraints() {
            for (const auto &[id, entry] : constraintEntries) {
                (void)id;
                wakeConstraint(entry);
            }
        }

        void snapshotConstraint(std::uint64_t id, ConstraintEntry &entry) {
            Constraint &source = *entry.instance;
            entry.bodyA = attachmentBody(source.attachmentA());
            entry.bodyB = attachmentBody(source.attachmentB());
            if (!source.enabled() || !entry.bodyA || !entry.bodyB || entry.bodyA == entry.bodyB)
                return;
            RigidBody &a = entries.at(entry.bodyA).body;
            RigidBody &b = entries.at(entry.bodyB).body;
            // Rows and inertia tensors make a snapshot large. Construct
            // directly in the reserved tick storage instead of copying it.
            auto &snapshot = tickSnapshots.emplace_back();
            snapshot.first = id;
            auto &joint = snapshot.second;
            joint.a = &a;
            joint.b = &b;
            joint.kind = source.kind();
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
            // Resolve through the Instance tree to include nested positional parents.
            joint.localA = compose(source.attachmentA()->physicalOwner()->worldPFrame().inverse(),
                                   source.attachmentA()->worldPFrame());
            joint.localB = compose(source.attachmentB()->physicalOwner()->worldPFrame().inverse(),
                                   source.attachmentB()->worldPFrame());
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
            entry.body = std::move(next);
            ++queryVersion;
            if (entry.body.mode != BodyMode::Kinematic)
                entry.kinematicTarget.reset();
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

        void tick() {
            if (ticking)
                throw std::logic_error("simulation cannot be stepped recursively");
            struct TickGuard {
                bool &active;
                explicit TickGuard(bool &value) : active{value} { active = true; }
                ~TickGuard() { active = false; }
            } guard{ticking};
            owner.PreSimulation.fire(settings.fixedTimeStep);
            flushWakes();
            tickContacts.clear();
            const auto tickStart = std::chrono::steady_clock::now();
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
            for (std::uint64_t id : order)
                solverBodies.push_back({&entries.at(id).body});
            layTerrain(order);
            if (!terrainBody.colliders.empty())
                solverBodies.push_back({&terrainBody});
            for (std::uint64_t id : order) {
                Entry &entry = entries.at(id);
                if (entry.body.mode != BodyMode::Kinematic)
                    continue;
                entry.body.linearVelocity = glm::vec3{0.0f};
                entry.body.angularVelocity = glm::vec3{0.0f};
                if (!entry.kinematicTarget)
                    continue;
                const PFrame &target = *entry.kinematicTarget;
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
            const float deltaTime = settings.fixedTimeStep / static_cast<float>(settings.substeps);
            // Solver snapshots are used during the substeps only. Instance callbacks
            // are delivered later, so destroying an endpoint cannot invalidate a pass.
            std::vector<std::pair<std::uint64_t, detail::SolverConstraint>> &snapshots = tickSnapshots;
            snapshots.clear();
            snapshots.reserve(constraintEntries.size());
            for (auto &[id, entry] : constraintEntries)
                snapshotConstraint(id, entry);
            diagnostics.activeConstraints = snapshots.size();
            std::vector<detail::SolverConstraint *> &constraints = tickConstraints;
            constraints.clear();
            constraints.reserve(snapshots.size());
            for (auto &[id, joint] : snapshots) {
                (void)id;
                constraints.push_back(&joint);
            }
            // Constraint chains can be stored in either order, so propagate
            // activity until every dynamic body connected to motion is awake.
            bool wokeBody;
            do {
                wokeBody = false;
                const auto active = [](const RigidBody &body) {
                    return (body.mode == BodyMode::Dynamic && !body.sleeping) ||
                           (body.mode == BodyMode::Kinematic &&
                            (glm::length(body.linearVelocity) > 0.0f || glm::length(body.angularVelocity) > 0.0f));
                };
                for (auto &[id, joint] : snapshots) {
                    (void)id;
                    if (joint.a->mode == BodyMode::Dynamic && joint.a->sleeping && active(*joint.b)) {
                        joint.a->sleeping = false;
                        joint.a->sleepTime = 0.0f;
                        wokeBody = true;
                    }
                    if (joint.b->mode == BodyMode::Dynamic && joint.b->sleeping && active(*joint.a)) {
                        joint.b->sleeping = false;
                        joint.b->sleepTime = 0.0f;
                        wokeBody = true;
                    }
                }
            } while (wokeBody);
            substepCache.beginTick();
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
                for (auto &[id, joint] : snapshots) {
                    (void)id;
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
                    const float anchorError = joint.kind == ConstraintKind::Spring
                        ? (joint.stiffness > 0.0f ? std::abs(glm::length(translationError) - joint.restLength) : 0.0f)
                        : glm::length(translationError);
                    diagnostics.maxAnchorError = std::max(diagnostics.maxAnchorError, anchorError);
                    const glm::quat targetRotation = joint.kind == ConstraintKind::Motor
                        ? a.rotation * joint.target.rotation : a.rotation;
                    glm::quat relative = glm::normalize(glm::conjugate(targetRotation) * b.rotation);
                    if (relative.w < 0.0f) relative = -relative;
                    float angularError = 0.0f;
                    if (joint.kind == ConstraintKind::Weld || joint.kind == ConstraintKind::Prismatic ||
                        joint.kind == ConstraintKind::Motor) {
                        angularError = 2.0f * std::acos(glm::clamp(relative.w, 0.0f, 1.0f));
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
            }
            detail::updateSleeping(solverBodies, contactCache, constraints, settings.gravity, settings.fixedTimeStep);

            // Writeback callbacks may reconfigure a joint before its break is delivered.

            std::map<std::uint64_t, std::uint64_t> breakRevisions;
            for (const auto &[id, joint] : snapshots)
                if (joint.broken) breakRevisions.emplace(id, constraintEntries.at(id).revision);

            // Write parents before children so each local pose is calculated against
            // its parent's final world pose, regardless of body creation order.
            // Keep ID order intact for the next tick and for contact events.
            // Sort compact keys so comparisons need no body table lookups.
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
                    if (!entry.kinematicTarget)
                        continue;
                    entry.body.worldPose = *entry.kinematicTarget;
                    entry.kinematicTarget.reset();
                }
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
            diagnostics.candidatePairs = solverDiagnostics.candidatePairs;
            diagnostics.contactPoints = solverDiagnostics.contactPoints;
            diagnostics.maxPenetration = solverDiagnostics.maxPenetration;
            diagnostics.collisionMilliseconds = solverDiagnostics.collisionMilliseconds;
            diagnostics.solverMilliseconds = solverDiagnostics.solverMilliseconds;
            diagnostics.simulationMilliseconds = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - tickStart).count();
            owner.PostSimulation.fire(settings.fixedTimeStep);
        }

        Simulation &owner;
        World &world;
        // Ground surfaces (terrain) and the static body carrying their
        // per-tick contact patches (layTerrain).
        std::vector<const HeightFieldSource *> heightFields;
        RigidBody terrainBody;
        SimulationSettings settings;
        SimulationDiagnostics diagnostics;
        std::unique_ptr<detail::Workers> workers;
        float accumulator{};
        float timeScale{1.0f};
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
        std::vector<detail::SolverConstraint *> tickConstraints;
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
        // Spatial index for ray and sphere queries. Fighters cast many short
        // rays (feet, ground, gaps) every tick; testing every collider in a
        // world of thousands of static props made each ray O(bodies). Static
        // colliders live in an xz grid rebuilt lazily when any static body
        // (or the set of bodies) changes; moving bodies and oversize statics
        // are tested every query. The answer is the minimum over (distance,
        // body id) either way, so it does not depend on what is visited first.
        struct QueryItem { const Entry *entry; std::uint64_t id; std::size_t collider; };
        struct QueryGrid {
            std::uint64_t version{0};
            std::vector<QueryItem> gridded;
            std::vector<QueryItem> loose;
            std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> cells;
            std::vector<std::uint32_t> stamp;
            std::uint32_t pass{0};
        };
        static constexpr float kQueryCell = 8.0f;
        std::uint64_t queryVersion{1};
        // Statics a script keeps moving (anchored parts posed each frame):
        // tested every query with their live pose instead of being gridded,
        // so moving them never forces a rebuild after the first time.
        std::unordered_set<std::uint64_t> movedStatics;
        void staticMoved(const std::uint64_t id, const RigidBody &body) {
            if (body.mode == BodyMode::Static && movedStatics.insert(id).second)
                ++queryVersion;
        }
        mutable QueryGrid queryGrid;

        static std::uint64_t cellKey(const int x, const int z) {
            return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) |
                   static_cast<std::uint32_t>(z);
        }

        const QueryGrid &grid() const {
            QueryGrid &g = queryGrid;
            if (g.version == queryVersion)
                return g;
            g.version = queryVersion;
            g.gridded.clear();
            g.loose.clear();
            g.cells.clear();
            for (const auto &[id, entry] : entries) {
                for (std::size_t index = 0; index < entry.body.colliders.size(); ++index) {
                    const QueryItem item{&entry, id, index};
                    if (entry.body.mode != BodyMode::Static || movedStatics.contains(id)) {
                        g.loose.push_back(item);
                        continue;
                    }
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
                    const auto slot = static_cast<std::uint32_t>(g.gridded.size());
                    g.gridded.push_back(item);
                    for (int x = x0; x <= x1; ++x)
                        for (int z = z0; z <= z1; ++z)
                            g.cells[cellKey(x, z)].push_back(slot);
                }
            }
            g.stamp.assign(g.gridded.size(), 0);
            g.pass = 0;
            return g;
        }

        // Calls visit(id, entry, colliderIndex) for every collider that may
        // touch the swept box [lo, hi] (each at most once), or for every
        // collider when the box spans too many cells to be worth it.
        template <typename Visit>
        void forCandidates(const glm::vec3 lo, const glm::vec3 hi, Visit &&visit) const {
            const QueryGrid &g = grid();
            for (const QueryItem &item : g.loose)
                visit(item.id, *item.entry, item.collider);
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
        validateSettings(settings);
        if (settings.workerCount != impl_->settings.workerCount)
            impl_->workers = std::make_unique<detail::Workers>(settings.workerCount);
        impl_->settings = settings;
        for (auto &[id, entry] : impl_->entries) {
            entry.body.sleeping = false;
            entry.body.sleepTime = 0.0f;
        }
        impl_->contactCache.clear();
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
        impl_->accumulator = std::min(impl_->accumulator + deltaSeconds * impl_->timeScale, maxTime);
        const float budget = impl_->settings.frameBudgetSeconds;
        const auto started = std::chrono::steady_clock::now();
        while (impl_->accumulator >= impl_->settings.fixedTimeStep) {
            impl_->tick();
            impl_->accumulator -= impl_->settings.fixedTimeStep;
            if (budget > 0.0f &&
                std::chrono::duration<float>(std::chrono::steady_clock::now() - started).count() > budget) {
                // Out of time: keep at most one tick owed so the next frame
                // does not inherit the whole backlog.
                impl_->accumulator = std::min(impl_->accumulator, impl_->settings.fixedTimeStep);
                break;
            }
        }
    }

    void Simulation::step() {
        impl_->tick();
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
        std::unordered_map<const RigidBody *, std::uint64_t> handles;
        handles.reserve(impl_->entries.size());
        for (const auto &[id, entry] : impl_->entries) handles.emplace(&entry.body, id);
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

    void Simulation::setKinematicTarget(BodyHandle handle, PFrame target) {
        RigidBody &body = impl_->require(handle);
        const auto &rotation = target.rotation;
        if (body.mode != BodyMode::Kinematic || !finite(target.position) ||
            !std::isfinite(rotation.w) || !std::isfinite(rotation.x) ||
            !std::isfinite(rotation.y) || !std::isfinite(rotation.z) ||
            glm::dot(rotation, rotation) <= 1e-12f)
            throw std::invalid_argument("invalid kinematic target");
        target.rotation = glm::normalize(target.rotation);
        impl_->entries.at(handle.value).kinematicTarget = target;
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
                if (!matchesFilter(collider, BodyHandle{id}, filter) ||
                    !mayReach(collider, entry.body.worldPose, center, glm::vec3{0.0f}, 0.0f, radius))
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
                if (!matchesFilter(collider, BodyHandle{id}, filter) ||
                    !mayReach(collider, entry.body.worldPose, origin, direction, maxDistance, 0.0f))
                    return;
                const auto hit = detail::rayCastCollider(collider, entry.body.worldPose,
                                                         origin, direction, maxDistance);
                if (!hit || (closest && (hit->distance > closest->distance ||
                    (hit->distance == closest->distance && BodyHandle{id} > closest->body))))
                    return;
                closest = QueryHit{BodyHandle{id}, index, origin + direction * hit->distance,
                                   hit->normal, hit->distance};
            });
        return closest;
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
                if (!matchesFilter(collider, BodyHandle{id}, filter) ||
                    !mayReach(collider, entry.body.worldPose, center, direction, maxDistance, radius))
                    return;
                const auto hit = detail::sweepSphereCollider(collider, entry.body.worldPose,
                                                             center, radius, direction, maxDistance);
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
