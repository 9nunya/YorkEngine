#include "engine/physics/detail/constraints.hxx"

#include <algorithm>
#include <cmath>

namespace york::engine::physics::detail {
    namespace {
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
        void linearRow(SolverConstraint &joint, glm::vec3 axis, glm::vec3 offsetA, glm::vec3 offsetB,
                       float targetVelocity, float deltaTime, float limit) {
            RigidBody &a = *joint.a, &b = *joint.b;
            const float inverseMass = a.inverseMass + b.inverseMass + glm::dot(axis,
                glm::cross(inverseInertia(a) * glm::cross(offsetA, axis), offsetA) +
                glm::cross(inverseInertia(b) * glm::cross(offsetB, axis), offsetB));
            if (inverseMass < 1e-10f) return;
            const float relative = glm::dot(pointVelocity(b, offsetB) - pointVelocity(a, offsetA), axis);
            const glm::vec3 previous = joint.linearImpulse;
            joint.linearImpulse = clampLength(previous + axis * ((targetVelocity - relative) / inverseMass), limit * deltaTime);
            const glm::vec3 impulse = joint.linearImpulse - previous;
            a.linearVelocity -= impulse * a.inverseMass;
            b.linearVelocity += impulse * b.inverseMass;
            a.angularVelocity -= inverseInertia(a) * glm::cross(offsetA, impulse);
            b.angularVelocity += inverseInertia(b) * glm::cross(offsetB, impulse);
        }
        void angularRow(SolverConstraint &joint, glm::vec3 axis, float targetVelocity,
                        float deltaTime, float limit) {
            RigidBody &a = *joint.a, &b = *joint.b;
            const float inverseMass = glm::dot(axis, (inverseInertia(a) + inverseInertia(b)) * axis);
            if (inverseMass < 1e-10f) return;
            const float relative = glm::dot(b.angularVelocity - a.angularVelocity, axis);
            const glm::vec3 previous = joint.angularImpulse;
            joint.angularImpulse = clampLength(previous + axis * ((targetVelocity - relative) / inverseMass), limit * deltaTime);
            const glm::vec3 impulse = joint.angularImpulse - previous;
            a.angularVelocity -= inverseInertia(a) * impulse;
            b.angularVelocity += inverseInertia(b) * impulse;
        }
        void axisRow(SolverConstraint &joint, glm::vec3 axis, glm::vec3 offsetA, glm::vec3 offsetB,
                     bool angular, float targetVelocity, float minimumImpulse, float maximumImpulse,
                     float &accumulated) {
            RigidBody &a = *joint.a, &b = *joint.b;
            const glm::mat3 ia = inverseInertia(a), ib = inverseInertia(b);
            float effective = glm::dot(axis, (ia + ib) * axis);
            float relative = glm::dot(b.angularVelocity - a.angularVelocity, axis);
            if (!angular) {
                effective = a.inverseMass + b.inverseMass + glm::dot(axis,
                    glm::cross(ia * glm::cross(offsetA, axis), offsetA) +
                    glm::cross(ib * glm::cross(offsetB, axis), offsetB));
                relative = glm::dot(pointVelocity(b, offsetB) - pointVelocity(a, offsetA), axis);
            }
            if (effective < 1e-10f) return;
            const float previous = accumulated;
            accumulated = std::clamp(previous + (targetVelocity - relative) / effective,
                                     minimumImpulse, maximumImpulse);
            const glm::vec3 impulse = axis * (accumulated - previous);
            if (angular) {
                a.angularVelocity -= ia * impulse;
                b.angularVelocity += ib * impulse;
                joint.angularImpulse += impulse;
            } else {
                a.linearVelocity -= impulse * a.inverseMass;
                b.linearVelocity += impulse * b.inverseMass;
                a.angularVelocity -= ia * glm::cross(offsetA, impulse);
                b.angularVelocity += ib * glm::cross(offsetB, impulse);
                joint.linearImpulse += impulse;
            }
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
    }

    void solveConstraint(SolverConstraint &joint, float dt) {
        if (joint.broken) return;
        const PFrame frameA = compose(joint.a->worldPose, joint.localA);
        const PFrame frameB = compose(joint.b->worldPose, joint.localB);
        const glm::vec3 offsetA = frameA.position - center(*joint.a);
        const glm::vec3 offsetB = frameB.position - center(*joint.b);
        const glm::mat3 axes = glm::mat3_cast(frameA.rotation);
        const glm::vec3 error = frameB.position - frameA.position;
        constexpr float bias = 0.2f;
        const float unlimited = std::numeric_limits<float>::infinity();

        if (joint.kind == ConstraintKind::Spring) {
            const float length = glm::length(error);
            const glm::vec3 axis = length > 1e-6f ? error / length : axes[0];
            const float relative = glm::dot(pointVelocity(*joint.b, offsetB) - pointVelocity(*joint.a, offsetA), axis);
            const float force = -joint.stiffness * (length - joint.restLength) - joint.damping * relative;
            // Apply the force directly at each anchor once per substep. Effective
            // mass depends on the offsets, so a center-mass velocity target is wrong.
            if (!joint.forceApplied) {
                joint.forceApplied = true;
                const glm::vec3 impulse = axis * (glm::clamp(force, -joint.maxForce, joint.maxForce) * dt);
                joint.linearImpulse = impulse;
                joint.a->linearVelocity -= impulse * joint.a->inverseMass;
                joint.b->linearVelocity += impulse * joint.b->inverseMass;
                joint.a->angularVelocity -= inverseInertia(*joint.a) * glm::cross(offsetA, impulse);
                joint.b->angularVelocity += inverseInertia(*joint.b) * glm::cross(offsetB, impulse);
            }
        } else if (joint.kind == ConstraintKind::Motor) {
            if (joint.forceApplied) return;
            joint.forceApplied = true;
            // The drive is a spring-damper solved implicitly: its force is the one
            // that holds after the velocity change it causes this substep. Applied
            // explicitly, damping overshoots and reverses sign every substep once
            // damping * dt exceeds twice the effective mass, which light bodies
            // (a hand, a foot, any limb about its own long axis) reach at ordinary
            // gains; the drive then chatters at its force and torque caps.
            const float response = joint.damping + joint.stiffness * dt;
            const glm::mat3 inverseInertiaA = inverseInertia(*joint.a);
            const glm::mat3 inverseInertiaB = inverseInertia(*joint.b);
            const glm::vec3 desiredOffset = frameA.rotation * joint.target.position;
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
                    (-joint.stiffness * (error - desiredOffset) - response * velocity),
                joint.maxForce);
            const glm::vec3 impulse = force * dt;
            joint.linearImpulse = impulse;
            joint.a->linearVelocity -= impulse * joint.a->inverseMass;
            joint.b->linearVelocity += impulse * joint.b->inverseMass;
            joint.a->angularVelocity -= inverseInertiaA * glm::cross(offsetA, impulse);
            joint.b->angularVelocity += inverseInertiaB * glm::cross(offsetB, impulse);
            const glm::quat target = frameA.rotation * joint.target.rotation;
            const glm::vec3 rotationError = angularError(target, frameB.rotation);
            const glm::vec3 relativeAngular = joint.b->angularVelocity - joint.a->angularVelocity;
            const glm::mat3 angularMobility = inverseInertiaA + inverseInertiaB;
            const glm::vec3 torque = clampLength(
                glm::inverse(glm::mat3{1.0f} + angularMobility * (response * dt)) *
                    (joint.stiffness * rotationError - response * relativeAngular),
                joint.maxTorque);
            joint.angularImpulse = torque * dt;
            joint.a->angularVelocity -= inverseInertiaA * joint.angularImpulse;
            joint.b->angularVelocity += inverseInertiaB * joint.angularImpulse;
        } else {
            for (int axis = 0; axis < 3; ++axis) {
                if (joint.kind == ConstraintKind::Prismatic && axis == 0) continue;
                const float velocity = -bias * glm::dot(error, axes[axis]) / dt;
                linearRow(joint, axes[axis], offsetA, offsetB, velocity, dt, unlimited);
            }
        }

        if (joint.kind == ConstraintKind::BallSocket && joint.limitsEnabled) {
            const glm::vec3 axisA = axes[0];
            const glm::vec3 axisB = frameB.rotation * glm::vec3{1, 0, 0};
            const glm::vec3 cross = glm::cross(axisA, axisB);
            const float sine = glm::length(cross);
            const float swing = std::atan2(sine, glm::clamp(glm::dot(axisA, axisB), -1.0f, 1.0f));
            if (swing > joint.maxSwing) {
                // At 180 degrees the cross product is zero, but any perpendicular
                // axis can rotate the attachment back toward the allowed cone.
                const glm::vec3 correctionAxis = sine > 1e-6f ? cross / sine : axes[1];
                axisRow(joint, correctionAxis, offsetA, offsetB, true,
                        -bias * (swing - joint.maxSwing) / dt, -unlimited, 0.0f, joint.swingImpulse);
            }
            const float twist = hingeAngle(frameA.rotation, frameB.rotation);
            const bool lower = twist < joint.lowerLimit;
            const bool upper = twist > joint.upperLimit;
            if (lower || upper)
                axisRow(joint, axisA, offsetA, offsetB, true,
                        -bias * (twist - (lower ? joint.lowerLimit : joint.upperLimit)) / dt,
                        lower ? 0.0f : -unlimited, lower ? unlimited : 0.0f, joint.limitImpulse);
        }

        if (joint.kind == ConstraintKind::Prismatic) {
            const float position = glm::dot(error, axes[0]);
            const bool lower = joint.limitsEnabled && position < joint.lowerLimit;
            const bool upper = joint.limitsEnabled && position > joint.upperLimit;
            if (lower || upper) {
                const float target = -bias * (position - (lower ? joint.lowerLimit : joint.upperLimit)) / dt;
                axisRow(joint, axes[0], offsetA, offsetB, false, target,
                        lower ? 0.0f : -unlimited, lower ? unlimited : 0.0f, joint.limitImpulse);
            }
            if (joint.motorEnabled) {
                float speed = joint.motorSpeed;
                if (joint.limitsEnabled && ((position <= joint.lowerLimit && speed < 0.0f) ||
                                            (position >= joint.upperLimit && speed > 0.0f))) speed = 0.0f;
                axisRow(joint, axes[0], offsetA, offsetB, false, speed,
                        -joint.maxForce * dt, joint.maxForce * dt, joint.motorImpulse);
            }
        }

        if (joint.kind == ConstraintKind::Weld || joint.kind == ConstraintKind::Hinge ||
            joint.kind == ConstraintKind::Prismatic) {
            const glm::quat target = frameA.rotation;
            const glm::vec3 errorRotation = angularError(target, frameB.rotation);
            for (int axis = 0; axis < 3; ++axis) {
                if (joint.kind == ConstraintKind::Hinge && axis == 0) continue;
                angularRow(joint, axes[axis], bias * glm::dot(errorRotation, axes[axis]) / dt, dt, unlimited);
            }
            if (joint.kind == ConstraintKind::Hinge) {
                const float angle = hingeAngle(frameA.rotation, frameB.rotation);
                const bool lower = joint.limitsEnabled && angle < joint.lowerLimit;
                const bool upper = joint.limitsEnabled && angle > joint.upperLimit;
                if (lower || upper) {
                    const float velocity = -bias * (angle - (lower ? joint.lowerLimit : joint.upperLimit)) / dt;
                    axisRow(joint, axes[0], offsetA, offsetB, true, velocity,
                            lower ? 0.0f : -unlimited, lower ? unlimited : 0.0f, joint.limitImpulse);
                }
                if (joint.motorEnabled) {
                    float speed = joint.motorSpeed;
                    if (joint.limitsEnabled && ((angle <= joint.lowerLimit && speed < 0.0f) ||
                                                (angle >= joint.upperLimit && speed > 0.0f))) speed = 0.0f;
                    axisRow(joint, axes[0], offsetA, offsetB, true, speed,
                            -joint.maxTorque * dt, joint.maxTorque * dt, joint.motorImpulse);
                }
            }
        }
    }
}
