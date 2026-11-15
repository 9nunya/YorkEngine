#include "engine/physics/simulation.hxx"

#include <algorithm>
#include <chrono>
#include <cmath>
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
            return handle != filter.ignore && (collider.filter.category & filter.mask) != 0 &&
                   (filter.category & collider.filter.mask) != 0 &&
                   (filter.includeSensors || !collider.filter.sensor);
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
                if (auto *positional = dynamic_cast<PositionalInstance *>(parent))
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
                if (movingWithinWorld.erase(instance) != 0) {
                    const auto id = instanceIds.find(instance);
                    if (id != instanceIds.end()) {
                        Entry &entry = entries.at(id->second);
                        entry.body.worldPose = entry.instance->worldPFrame();
                        invalidateContacts(entry.body);
                    }
                } else {
                    track(*instance);
                }
                invalidateConstraintSnapshots(*instance);
                wakeConstraints();
            });
            removing = world.DescendantRemoving.connect([this](Instance *, Instance *instance) {
                if (instance != nullptr) {
                    invalidateConstraintSnapshots(*instance);
                    wakeConstraints();
                    if (!movingWithinWorld.contains(instance)) untrack(*instance);
                }
            });
            for (Instance *instance : world.descendants())
                track(*instance);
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
                            invalidateConstraintSnapshots(*attachment);
                            wakeConstraints();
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
                invalidateContacts(found->second.body);
            });
            entry.destroying = physical->Destroying.connect([this, physical](Instance *) {
                untrack(*physical);
            });
            ids.emplace(physical, id);
            instanceIds.emplace(&instance, id);
            entries.emplace(id, std::move(entry));
        }

        void invalidateContacts(RigidBody &body) {
            // A removed or edited support must wake its former contact island.
            body.sleeping = false;
            body.sleepTime = 0.0f;
            std::unordered_set<const RigidBody *> affected{&body};
            bool changed;
            do {
                changed = false;
                for (const detail::Contact &contact : contactCache) {
                    if (affected.contains(contact.a) && contact.b->mode == BodyMode::Dynamic &&
                        affected.insert(contact.b).second) changed = true;
                    if (affected.contains(contact.b) && contact.a->mode == BodyMode::Dynamic &&
                        affected.insert(contact.a).second) changed = true;
                }
                for (const auto &[id, joint] : constraintEntries) {
                    (void)id;
                    if (!joint.instance->enabled()) continue;
                    const auto a = entries.find(joint.bodyA);
                    const auto b = entries.find(joint.bodyB);
                    if (a == entries.end() || b == entries.end()) continue;
                    if (affected.contains(&a->second.body) && b->second.body.mode == BodyMode::Dynamic &&
                        affected.insert(&b->second.body).second) changed = true;
                    if (affected.contains(&b->second.body) && a->second.body.mode == BodyMode::Dynamic &&
                        affected.insert(&a->second.body).second) changed = true;
                }
            } while (changed);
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
            invalidateContacts(entry.body);
            entry.changed.disconnect();
            entry.transform.disconnect();
            entry.destroying.disconnect();
            entries.erase(id);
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

        void wakeBody(std::uint64_t id) {
            const auto found = entries.find(id);
            if (found != entries.end()) invalidateContacts(found->second.body);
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

        void wakeConstraints() {
            for (const auto &[id, entry] : constraintEntries) {
                (void)id;
                wakeConstraint(entry);
            }
        }

        std::optional<detail::SolverConstraint> makeConstraint(ConstraintEntry &entry) {
            Constraint &source = *entry.instance;
            entry.bodyA = attachmentBody(source.attachmentA());
            entry.bodyB = attachmentBody(source.attachmentB());
            if (!source.enabled() || !entry.bodyA || !entry.bodyB || entry.bodyA == entry.bodyB)
                return std::nullopt;
            RigidBody &a = entries.at(entry.bodyA).body;
            RigidBody &b = entries.at(entry.bodyB).body;
            detail::SolverConstraint joint;
            joint.a = &a;
            joint.b = &b;
            // Resolve through the Instance tree to include nested positional parents.
            joint.localA = compose(source.attachmentA()->physicalOwner()->worldPFrame().inverse(),
                                   source.attachmentA()->worldPFrame());
            joint.localB = compose(source.attachmentB()->physicalOwner()->worldPFrame().inverse(),
                                   source.attachmentB()->worldPFrame());
            joint.kind = source.kind();
            joint.collideConnected = source.collideConnected();
            joint.breakForce = source.breakForce();
            joint.breakTorque = source.breakTorque();
            if (auto *ball = dynamic_cast<BallSocketConstraint *>(&source)) {
                joint.limitsEnabled = ball->limitsEnabled();
                joint.maxSwing = ball->maxSwing();
                joint.lowerLimit = ball->lowerTwist();
                joint.upperLimit = ball->upperTwist();
            } else if (auto *hinge = dynamic_cast<HingeConstraint *>(&source)) {
                joint.motorEnabled = hinge->motorEnabled();
                joint.motorSpeed = hinge->motorSpeed();
                joint.maxTorque = hinge->maxTorque();
                joint.limitsEnabled = hinge->limitsEnabled();
                joint.lowerLimit = hinge->lowerLimit();
                joint.upperLimit = hinge->upperLimit();
            } else if (auto *prismatic = dynamic_cast<PrismaticConstraint *>(&source)) {
                joint.motorEnabled = prismatic->motorEnabled();
                joint.motorSpeed = prismatic->motorSpeed();
                joint.maxForce = prismatic->maxForce();
                joint.limitsEnabled = prismatic->limitsEnabled();
                joint.lowerLimit = prismatic->lowerLimit();
                joint.upperLimit = prismatic->upperLimit();
            } else if (auto *spring = dynamic_cast<SpringConstraint *>(&source)) {
                joint.restLength = spring->restLength();
                joint.stiffness = spring->stiffness();
                joint.damping = spring->damping();
                joint.maxForce = spring->maxForce();
            } else if (auto *motor = dynamic_cast<MotorConstraint *>(&source)) {
                joint.target = motor->target();
                joint.maxForce = motor->maxForce();
                joint.maxTorque = motor->maxTorque();
                joint.stiffness = motor->stiffness();
                joint.damping = motor->damping();
            }
            return joint;
        }

        void refresh(std::uint64_t id) {
            const auto found = entries.find(id);
            if (found == entries.end())
                return;
            Entry &entry = found->second;
            invalidateContacts(entry.body);
            RigidBody next = makeRigidBody(entry.instance->physicsDescription(), entry.body.worldPose);
            next.linearVelocity = entry.body.linearVelocity;
            next.angularVelocity = entry.body.angularVelocity;
            next.force = entry.body.force;
            next.torque = entry.body.torque;
            entry.body = std::move(next);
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
            for (const auto &[first, second] : detail::candidatePairs(bodies, settings.useSimd)) {
                if (suppressed.contains({order[first], order[second]})) continue;
                const auto a = entries.find(order[first]);
                const auto b = entries.find(order[second]);
                    for (std::size_t indexA = 0; indexA < a->second.body.colliders.size(); ++indexA) {
                        const auto &colliderA = a->second.body.colliders[indexA];
                        for (std::size_t indexB = 0; indexB < b->second.body.colliders.size(); ++indexB) {
                            const auto &colliderB = b->second.body.colliders[indexB];
                            if (!(colliderA.filter.category & colliderB.filter.mask) ||
                                !(colliderB.filter.category & colliderA.filter.mask))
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
            const auto tickStart = std::chrono::steady_clock::now();
            detail::SolverDiagnostics solverDiagnostics;
            diagnostics = {};
            diagnostics.bodies = entries.size();
            // Stable ID order makes the solver independent of unordered-map iteration order.
            std::vector<std::uint64_t> order;
            order.reserve(entries.size());
            for (const auto &[id, entry] : entries) {
                (void)entry;
                order.push_back(id);
            }
            std::sort(order.begin(), order.end());

            std::vector<detail::SolverBody> solverBodies;
            solverBodies.reserve(order.size());
            for (std::uint64_t id : order)
                solverBodies.push_back({&entries.at(id).body});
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
            std::vector<std::pair<std::uint64_t, detail::SolverConstraint>> snapshots;
            snapshots.reserve(constraintEntries.size());
            for (auto &[id, entry] : constraintEntries)
                if (auto joint = makeConstraint(entry)) snapshots.emplace_back(id, *joint);
            diagnostics.activeConstraints = snapshots.size();
            std::vector<detail::SolverConstraint *> constraints;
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
            for (unsigned index = 0; index < settings.substeps; ++index) {
                detail::simulateSubstep(solverBodies, settings.gravity, deltaTime,
                                        settings.solverIterations, contactCache, solverDiagnostics, constraints,
                                        *workers, settings.useSimd);
                for (auto &[id, joint] : snapshots) {
                    (void)id;
                    if (!joint.broken) {
                        // Sum each substep's net impulses and normalize by the fixed
                        // tick. This keeps a single impact comparable across substep
                        // counts while measuring sustained loads in N and N m.
                        joint.accumulatedLinearImpulse += glm::length(joint.linearImpulse);
                        joint.accumulatedAngularImpulse += glm::length(joint.angularImpulse);
                        if (joint.accumulatedLinearImpulse > joint.breakForce * settings.fixedTimeStep ||
                            joint.accumulatedAngularImpulse > joint.breakTorque * settings.fixedTimeStep)
                            joint.broken = true;
                    }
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
            std::stable_sort(order.begin(), order.end(), [this](std::uint64_t left, std::uint64_t right) {
                return treeDepth(*entries.at(left).instance) < treeDepth(*entries.at(right).instance);
            });
            for (std::uint64_t id : order) {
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
            // Event callbacks during transform propagation may have removed bodies.
            std::erase_if(order, [this](std::uint64_t id) { return !entries.contains(id); });
            std::sort(order.begin(), order.end());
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
        SimulationSettings settings;
        SimulationDiagnostics diagnostics;
        std::unique_ptr<detail::Workers> workers;
        float accumulator{};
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
        std::unordered_set<Instance *> movingWithinWorld;
        detail::ContactCache contactCache;
        std::map<ContactKey, ContactEvent> activeContacts;
        Event<Instance *, Instance *>::Connection reparenting;
        Event<Instance *, Instance *>::Connection added;
        Event<Instance *, Instance *>::Connection removing;
    };

    Simulation::Simulation(World &world, SimulationSettings settings)
        : impl_{std::make_unique<Impl>(*this, world, settings)} {}

    Simulation::~Simulation() = default;

    const SimulationSettings &Simulation::settings() const noexcept {
        return impl_->settings;
    }

    const SimulationDiagnostics &Simulation::diagnostics() const noexcept {
        return impl_->diagnostics;
    }

    void Simulation::setSettings(SimulationSettings settings) {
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
        impl_->accumulator = std::min(impl_->accumulator + deltaSeconds, maxTime);
        while (impl_->accumulator >= impl_->settings.fixedTimeStep) {
            impl_->tick();
            impl_->accumulator -= impl_->settings.fixedTimeStep;
        }
    }

    void Simulation::step() {
        impl_->tick();
    }

    std::optional<BodyHandle> Simulation::bodyFor(const PhysicalInstance &instance) const {
        const auto found = impl_->ids.find(const_cast<PhysicalInstance *>(&instance));
        return found == impl_->ids.end() ? std::nullopt :
               std::optional<BodyHandle>{BodyHandle{found->second}};
    }

    const RigidBody *Simulation::body(BodyHandle handle) const noexcept {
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
            impl_->invalidateContacts(body);
        body.linearVelocity = velocity;
    }

    void Simulation::setAngularVelocity(BodyHandle handle, glm::vec3 velocity) {
        if (!finite(velocity))
            throw std::invalid_argument("invalid angular velocity");
        RigidBody &body = impl_->require(handle);
        if (glm::dot(velocity, velocity) > 0.0f && body.sleeping)
            impl_->invalidateContacts(body);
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
                if (!matchesFilter(collider, BodyHandle{id}, filter))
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

    std::optional<QueryHit> Simulation::rayCast(glm::vec3 origin, glm::vec3 direction,
                                                 float maxDistance, QueryFilter filter) const {
        if (!finite(origin) || !finite(direction) || !std::isfinite(maxDistance) ||
            maxDistance < 0.0f || glm::dot(direction, direction) < 1e-12f)
            throw std::invalid_argument("invalid ray");
        direction = glm::normalize(direction);
        std::optional<QueryHit> closest;
        for (const auto &[id, entry] : impl_->entries) {
            for (std::size_t index = 0; index < entry.body.colliders.size(); ++index) {
                const Collider &collider = entry.body.colliders[index];
                if (!matchesFilter(collider, BodyHandle{id}, filter))
                    continue;
                const auto hit = detail::rayCastCollider(collider, entry.body.worldPose,
                                                         origin, direction, maxDistance);
                if (!hit || (closest && (hit->distance > closest->distance ||
                    (hit->distance == closest->distance && BodyHandle{id} > closest->body))))
                    continue;
                closest = QueryHit{BodyHandle{id}, index, origin + direction * hit->distance,
                                   hit->normal, hit->distance};
            }
        }
        return closest;
    }

    std::optional<QueryHit> Simulation::sweepSphere(glm::vec3 center, float radius, glm::vec3 direction,
                                                    float maxDistance, QueryFilter filter) const {
        if (!finite(center) || !finite(direction) || !std::isfinite(radius) || radius <= 0.0f ||
            !std::isfinite(maxDistance) || maxDistance < 0.0f || glm::dot(direction, direction) < 1e-12f)
            throw std::invalid_argument("invalid sphere sweep");
        direction = glm::normalize(direction);
        std::optional<QueryHit> closest;
        for (const auto &[id, entry] : impl_->entries) {
            for (std::size_t index = 0; index < entry.body.colliders.size(); ++index) {
                const Collider &collider = entry.body.colliders[index];
                if (!matchesFilter(collider, BodyHandle{id}, filter))
                    continue;
                const auto hit = detail::sweepSphereCollider(collider, entry.body.worldPose,
                                                             center, radius, direction, maxDistance);
                if (!hit || (closest && (hit->distance > closest->distance ||
                    (hit->distance == closest->distance && BodyHandle{id} > closest->body))))
                    continue;
                closest = QueryHit{BodyHandle{id}, index, center + direction * hit->distance - hit->normal * radius,
                                   hit->normal, hit->distance};
            }
        }
        return closest;
    }

    void Simulation::applyForce(BodyHandle handle, glm::vec3 force, glm::vec3 worldPoint) {
        if (!finite(force) || !finite(worldPoint))
            throw std::invalid_argument("invalid force");
        RigidBody &body = impl_->require(handle);
        if (body.mode != BodyMode::Dynamic)
            return;
        if (glm::dot(force, force) > 0.0f && body.sleeping)
            impl_->invalidateContacts(body);
        body.force += force;
        const glm::vec3 center = body.worldPose.transformPoint(body.massProperties.center);
        body.torque += glm::cross(worldPoint - center, force);
    }

    void Simulation::applyImpulse(BodyHandle handle, glm::vec3 impulse, glm::vec3 worldPoint) {
        if (!finite(impulse) || !finite(worldPoint))
            throw std::invalid_argument("invalid impulse");
        RigidBody &body = impl_->require(handle);
        if (body.mode != BodyMode::Dynamic)
            return;
        if (glm::dot(impulse, impulse) > 0.0f && body.sleeping)
            impl_->invalidateContacts(body);
        body.linearVelocity += impulse * body.inverseMass;
        const glm::vec3 center = body.worldPose.transformPoint(body.massProperties.center);
        body.angularVelocity += worldInverseInertia(body) * glm::cross(worldPoint - center, impulse);
    }
}
