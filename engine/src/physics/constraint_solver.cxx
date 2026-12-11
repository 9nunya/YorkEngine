#include "engine/physics/detail/constraints.hxx"

#include <algorithm>
#include <cmath>
#include <limits>

namespace york::engine::physics::detail {
    namespace {
        using Row = SolverConstraint::Row;
        using RowKind = SolverConstraint::RowKind;
        using Accumulator = SolverConstraint::Accumulator;

        constexpr float bias = 0.2f;
        constexpr float unlimited = std::numeric_limits<float>::infinity();

        glm::mat3 inverseInertia(const RigidBody &body) {
            const glm::mat3 rotation = glm::mat3_cast(body.worldPose.rotation);
            return rotation * body.inverseInertiaLocal * glm::transpose(rotation);
        }
        glm::vec3 center(const RigidBody &body) {
            return body.worldPose.transformPoint(body.massProperties.center);
        }
        glm::vec3 pointVelocity(const RigidBody &body, glm::vec3 offset) {
            return body.linearVelocity + glm::cross(body.angularVelocity, offset);
        }
        // Matrix form of the cross product: skew(a) * b == cross(a, b).
        glm::mat3 skew(glm::vec3 v) {
            return {0.0f, v.z, -v.y,
                    -v.z, 0.0f, v.x,
                    v.y, -v.x, 0.0f};
        }
        glm::vec3 clampLength(glm::vec3 value, float limit) {
            const float length = glm::length(value);
            return length > limit && length > 0.0f ? value * (limit / length) : value;
        }

        float hingeAngle(glm::quat a, glm::quat b) {
            glm::quat relative = glm::conjugate(a) * b;
            if (relative.w < 0.0f) relative = -relative;
            return 2.0f * std::atan2(relative.x, relative.w);
        }

        glm::vec3 angularError(glm::quat desired, glm::quat actual) {
            glm::quat delta = desired * glm::conjugate(actual);
            if (delta.w < 0.0f) delta = -delta;
            const glm::vec3 vector{delta.x, delta.y, delta.z};
            const float length = glm::length(vector);
            return length > 1e-8f ? vector * (2.0f * std::atan2(length, delta.w) / length) : glm::vec3{0};
        }

        float linearEffectiveMass(const SolverConstraint &joint, glm::vec3 axis) {
            return joint.a->inverseMass + joint.b->inverseMass + glm::dot(axis,
                glm::cross(joint.inverseInertiaA * glm::cross(joint.offsetA, axis), joint.offsetA) +
                glm::cross(joint.inverseInertiaB * glm::cross(joint.offsetB, axis), joint.offsetB));
        }

        float angularEffectiveMass(const SolverConstraint &joint, glm::vec3 axis) {
            return glm::dot(axis, (joint.inverseInertiaA + joint.inverseInertiaB) * axis);
        }

        // Rows whose effective mass is degenerate would apply nothing; leave them out.
        void addRow(SolverConstraint &joint, RowKind kind, glm::vec3 axis, float target,
                    float minimum = -unlimited, float maximum = unlimited, Accumulator accumulator = Accumulator::None) {
            const bool angular = kind == RowKind::Angular || kind == RowKind::AngularAxis;
            const float effective = angular ? angularEffectiveMass(joint, axis) : linearEffectiveMass(joint, axis);
            if (effective < 1e-10f) return;
            Row &row = joint.rows[joint.rowCount++];
            row = Row{axis, {}, {}, {}, {}, effective, target, minimum, maximum, kind, accumulator};
            row.angularA = angular ? axis : glm::cross(joint.offsetA, axis);
            row.angularB = angular ? axis : glm::cross(joint.offsetB, axis);
            row.responseA = joint.inverseInertiaA * row.angularA;
            row.responseB = joint.inverseInertiaB * row.angularB;
        }

        float &accumulated(SolverConstraint &joint, Accumulator accumulator) {
            switch (accumulator) {
                case Accumulator::Swing: return joint.swingImpulse;
                case Accumulator::Motor: return joint.motorImpulse;
                default: return joint.limitImpulse;
            }
        }

        void solveRow(SolverConstraint &joint, const Row &row) {
            RigidBody &a = *joint.a, &b = *joint.b;
            const bool angular = row.kind == RowKind::Angular || row.kind == RowKind::AngularAxis;
            float relative = glm::dot(b.angularVelocity, row.angularB) - glm::dot(a.angularVelocity, row.angularA);
            if (!angular) relative += glm::dot(b.linearVelocity - a.linearVelocity, row.axis);
            float lambda = (row.target - relative) / row.effectiveMass;
            if (row.kind == RowKind::LinearAxis || row.kind == RowKind::AngularAxis) {
                // Limits and motors clamp the impulse accumulated this substep.
                float &total = accumulated(joint, row.accumulator);
                const float previous = total;
                total = std::clamp(previous + lambda, row.minimum, row.maximum);
                lambda = total - previous;
            }
            if (angular) {
                joint.angularImpulse += row.axis * lambda;
            } else {
                joint.linearImpulse += row.axis * lambda;
                a.linearVelocity -= row.axis * (lambda * a.inverseMass);
                b.linearVelocity += row.axis * (lambda * b.inverseMass);
            }
            a.angularVelocity -= row.responseA * lambda;
            b.angularVelocity += row.responseB * lambda;
        }

        void applySpring(SolverConstraint &joint, float dt) {
            const float length = glm::length(joint.error);
            const glm::vec3 axis = length > 1e-6f ? joint.error / length : joint.axes[0];
            const float relative = glm::dot(pointVelocity(*joint.b, joint.offsetB) - pointVelocity(*joint.a, joint.offsetA), axis);
            const float force = -joint.stiffness * (length - joint.restLength) - joint.damping * relative;
            // Apply the force directly at each anchor once per substep. Effective
            // mass depends on the offsets, so a center-mass velocity target is wrong.
            const glm::vec3 impulse = axis * (glm::clamp(force, -joint.maxForce, joint.maxForce) * dt);
            joint.linearImpulse = impulse;
            joint.a->linearVelocity -= impulse * joint.a->inverseMass;
            joint.b->linearVelocity += impulse * joint.b->inverseMass;
            joint.a->angularVelocity -= joint.inverseInertiaA * glm::cross(joint.offsetA, impulse);
            joint.b->angularVelocity += joint.inverseInertiaB * glm::cross(joint.offsetB, impulse);
        }

        void applyMotor(SolverConstraint &joint, float dt) {
            // The drive is a spring-damper solved implicitly: its force is the one
            // that holds after the velocity change it causes this substep. Applied
            // explicitly, damping overshoots and reverses sign every substep once
            // damping * dt exceeds twice the effective mass, which light bodies
            // (a hand, a foot, any limb about its own long axis) reach at ordinary
            // gains; the drive then chatters at its force and torque caps.
            const float response = joint.damping + joint.stiffness * dt;
            const glm::mat3 &inverseInertiaA = joint.inverseInertiaA;
            const glm::mat3 &inverseInertiaB = joint.inverseInertiaB;
            const glm::vec3 offsetA = joint.offsetA, offsetB = joint.offsetB;
            const glm::vec3 desiredOffset = joint.frameA.rotation * joint.target.position;
            // The target offset rotates with attachment A, so its velocity must
            // include A's angular motion around the attachment origin.
            const glm::vec3 velocity = pointVelocity(*joint.b, offsetB) - pointVelocity(*joint.a, offsetA) -
                                       glm::cross(joint.a->angularVelocity, desiredOffset);
            // Relative anchor velocity gained per unit impulse (point mobility).
            const glm::mat3 skewA = skew(offsetA), skewB = skew(offsetB);
            const glm::mat3 linearMobility = glm::mat3{joint.a->inverseMass + joint.b->inverseMass} -
                                             skewA * inverseInertiaA * skewA - skewB * inverseInertiaB * skewB;
            const glm::vec3 force = clampLength(
                glm::inverse(glm::mat3{1.0f} + linearMobility * (response * dt)) *
                    (-joint.stiffness * (joint.error - desiredOffset) - response * velocity),
                joint.maxForce);
            const glm::vec3 impulse = force * dt;
            joint.linearImpulse = impulse;
            joint.a->linearVelocity -= impulse * joint.a->inverseMass;
            joint.b->linearVelocity += impulse * joint.b->inverseMass;
            joint.a->angularVelocity -= inverseInertiaA * glm::cross(offsetA, impulse);
            joint.b->angularVelocity += inverseInertiaB * glm::cross(offsetB, impulse);
            const glm::quat target = joint.frameA.rotation * joint.target.rotation;
            const glm::vec3 rotationError = angularError(target, joint.frameB.rotation);
            const glm::vec3 relativeAngular = joint.b->angularVelocity - joint.a->angularVelocity;
            const glm::mat3 angularMobility = inverseInertiaA + inverseInertiaB;
            const glm::vec3 torque = clampLength(
                glm::inverse(glm::mat3{1.0f} + angularMobility * (response * dt)) *
                    (joint.stiffness * rotationError - response * relativeAngular),
                joint.maxTorque);
            joint.angularImpulse = torque * dt;
            joint.a->angularVelocity -= inverseInertiaA * joint.angularImpulse;
            joint.b->angularVelocity += inverseInertiaB * joint.angularImpulse;
        }
    }

    void prepareConstraint(SolverConstraint &joint, float dt) {
        joint.rowCount = 0;
        if (joint.broken) return;
        // A spring with no stiffness and no damping applies nothing (rigs use
        // them to mark body pairs that must not collide).
        if (joint.kind == ConstraintKind::Spring && joint.stiffness == 0.0f && joint.damping == 0.0f) return;
        joint.frameA = compose(joint.a->worldPose, joint.localA);
        joint.frameB = compose(joint.b->worldPose, joint.localB);
        joint.offsetA = joint.frameA.position - center(*joint.a);
        joint.offsetB = joint.frameB.position - center(*joint.b);
        joint.axes = glm::mat3_cast(joint.frameA.rotation);
        joint.error = joint.frameB.position - joint.frameA.position;
        joint.inverseInertiaA = inverseInertia(*joint.a);
        joint.inverseInertiaB = inverseInertia(*joint.b);
        if (joint.kind == ConstraintKind::Spring || joint.kind == ConstraintKind::Motor) return;

        const glm::mat3 &axes = joint.axes;
        for (int axis = 0; axis < 3; ++axis) {
            if (joint.kind == ConstraintKind::Prismatic && axis == 0) continue;
            addRow(joint, RowKind::Linear, axes[axis], -bias * glm::dot(joint.error, axes[axis]) / dt);
        }

        if (joint.kind == ConstraintKind::BallSocket && joint.limitsEnabled) {
            const glm::vec3 axisA = axes[0];
            const glm::vec3 axisB = joint.frameB.rotation * glm::vec3{1, 0, 0};
            const glm::vec3 cross = glm::cross(axisA, axisB);
            const float sine = glm::length(cross);
            const float swing = std::atan2(sine, glm::clamp(glm::dot(axisA, axisB), -1.0f, 1.0f));
            if (swing > joint.maxSwing) {
                // At 180 degrees the cross product is zero, but any perpendicular
                // axis can rotate the attachment back toward the allowed cone.
                const glm::vec3 correctionAxis = sine > 1e-6f ? cross / sine : axes[1];
                addRow(joint, RowKind::AngularAxis, correctionAxis, -bias * (swing - joint.maxSwing) / dt,
                       -unlimited, 0.0f, Accumulator::Swing);
            }
            const float twist = hingeAngle(joint.frameA.rotation, joint.frameB.rotation);
            const bool lower = twist < joint.lowerLimit;
            const bool upper = twist > joint.upperLimit;
            if (lower || upper)
                addRow(joint, RowKind::AngularAxis, axisA,
                       -bias * (twist - (lower ? joint.lowerLimit : joint.upperLimit)) / dt,
                       lower ? 0.0f : -unlimited, lower ? unlimited : 0.0f, Accumulator::Limit);
        }

        if (joint.kind == ConstraintKind::Prismatic) {
            const float position = glm::dot(joint.error, axes[0]);
            const bool lower = joint.limitsEnabled && position < joint.lowerLimit;
            const bool upper = joint.limitsEnabled && position > joint.upperLimit;
            if (lower || upper)
                addRow(joint, RowKind::LinearAxis, axes[0],
                       -bias * (position - (lower ? joint.lowerLimit : joint.upperLimit)) / dt,
                       lower ? 0.0f : -unlimited, lower ? unlimited : 0.0f, Accumulator::Limit);
            if (joint.motorEnabled) {
                float speed = joint.motorSpeed;
                if (joint.limitsEnabled && ((position <= joint.lowerLimit && speed < 0.0f) ||
                                            (position >= joint.upperLimit && speed > 0.0f))) speed = 0.0f;
                addRow(joint, RowKind::LinearAxis, axes[0], speed,
                       -joint.maxForce * dt, joint.maxForce * dt, Accumulator::Motor);
            }
        }

        if (joint.kind == ConstraintKind::Weld || joint.kind == ConstraintKind::Hinge ||
            joint.kind == ConstraintKind::Prismatic) {
            const glm::vec3 errorRotation = angularError(joint.frameA.rotation, joint.frameB.rotation);
            for (int axis = 0; axis < 3; ++axis) {
                if (joint.kind == ConstraintKind::Hinge && axis == 0) continue;
                addRow(joint, RowKind::Angular, axes[axis], bias * glm::dot(errorRotation, axes[axis]) / dt);
            }
            if (joint.kind == ConstraintKind::Hinge) {
                const float angle = hingeAngle(joint.frameA.rotation, joint.frameB.rotation);
                const bool lower = joint.limitsEnabled && angle < joint.lowerLimit;
                const bool upper = joint.limitsEnabled && angle > joint.upperLimit;
                if (lower || upper)
                    addRow(joint, RowKind::AngularAxis, axes[0],
                           -bias * (angle - (lower ? joint.lowerLimit : joint.upperLimit)) / dt,
                           lower ? 0.0f : -unlimited, lower ? unlimited : 0.0f, Accumulator::Limit);
                if (joint.motorEnabled) {
                    float speed = joint.motorSpeed;
                    if (joint.limitsEnabled && ((angle <= joint.lowerLimit && speed < 0.0f) ||
                                                (angle >= joint.upperLimit && speed > 0.0f))) speed = 0.0f;
                    addRow(joint, RowKind::AngularAxis, axes[0], speed,
                           -joint.maxTorque * dt, joint.maxTorque * dt, Accumulator::Motor);
                }
            }
        }
    }

    void solveConstraint(SolverConstraint &joint, float dt) {
        if (joint.broken) return;
        if (joint.kind == ConstraintKind::Spring || joint.kind == ConstraintKind::Motor) {
            // Springs and motor drives apply their force once per substep.
            if (joint.forceApplied) return;
            joint.forceApplied = true;
            if (joint.kind == ConstraintKind::Spring) {
                if (joint.stiffness != 0.0f || joint.damping != 0.0f) applySpring(joint, dt);
            } else {
                applyMotor(joint, dt);
            }
            return;
        }
        for (std::uint8_t index = 0; index < joint.rowCount; ++index)
            solveRow(joint, joint.rows[index]);
    }
}
