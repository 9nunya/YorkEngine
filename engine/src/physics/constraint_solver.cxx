#include "engine/physics/detail/constraints.hxx"
#include "engine/physics/detail/solver_options.hxx"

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

        glm::vec3 pointVelocity(const RigidBody &body, glm::vec3 offset) {
            return body.linearVelocity + glm::cross(body.angularVelocity, offset);
        }
        // Static and kinematic bodies are shared read-only across islands: a joint
        // to one must not write its velocity, not even an unchanged one.
        void addSpin(RigidBody &body, glm::vec3 angular) {
            if (body.mode == BodyMode::Dynamic) body.angularVelocity += angular;
        }
        void takeSpin(RigidBody &body, glm::vec3 angular) {
            if (body.mode == BodyMode::Dynamic) body.angularVelocity -= angular;
        }
        void addVelocity(RigidBody &body, glm::vec3 linear, glm::vec3 angular) {
            if (body.mode != BodyMode::Dynamic) return;
            body.linearVelocity += linear;
            body.angularVelocity += angular;
        }
        void takeVelocity(RigidBody &body, glm::vec3 linear, glm::vec3 angular) {
            if (body.mode != BodyMode::Dynamic) return;
            body.linearVelocity -= linear;
            body.angularVelocity -= angular;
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
        // The lever arms r x n and W (r x n) are computed once and feed both the
        // effective mass and the row's response vectors (same expressions as before).
        void addRow(SolverConstraint &joint, RowKind kind, glm::vec3 axis, float target,
                    float minimum = -unlimited, float maximum = unlimited, Accumulator accumulator = Accumulator::None) {
            const bool angular = kind == RowKind::Angular || kind == RowKind::AngularAxis;
            glm::vec3 leverA = axis, leverB = axis, responseA, responseB;
            float effective;
            bool reciprocalRow = false;
            if (angular) {
                effective = angularEffectiveMass(joint, axis);
                if (effective < 1e-10f) return;
                responseA = joint.inverseInertiaA * leverA;
                responseB = joint.inverseInertiaB * leverB;
            } else {
                leverA = glm::cross(joint.offsetA, axis);
                leverB = glm::cross(joint.offsetB, axis);
                responseA = joint.inverseInertiaA * leverA;
                responseB = joint.inverseInertiaB * leverB;
                if (joint.reciprocalRows) {
                    // D = mu_a + mu_b + j_a.q_a + j_b.q_b from the lever arms and responses just formed.
                    effective = joint.a->inverseMass + joint.b->inverseMass + glm::dot(leverA, responseA) +
                                glm::dot(leverB, responseB);
                    reciprocalRow = effective >= 1e-10f;
                    if (!reciprocalRow) ++experimentCounters().reciprocalFallbacks;
                }
                // The ordinary form, also whenever the reciprocal one came out unusable:
                // only its own cutoff may leave a row out.
                if (!reciprocalRow) {
                    effective = joint.a->inverseMass + joint.b->inverseMass + glm::dot(axis,
                        glm::cross(responseA, joint.offsetA) + glm::cross(responseB, joint.offsetB));
                    if (effective < 1e-10f) return;
                }
            }
            Row &row = joint.rows[joint.rowCount++];
            row = Row{axis, {}, {}, {}, {}, effective, 0.0f, target, minimum, maximum, kind, accumulator};
            if (reciprocalRow) {
                row.reciprocal = 1.0f / effective;
                ++experimentCounters().reciprocalRows;
            }
            row.angularA = leverA;
            row.angularB = leverB;
            row.responseA = responseA;
            row.responseB = responseB;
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
            float lambda = row.reciprocal != 0.0f ? (row.target - relative) * row.reciprocal
                                                  : (row.target - relative) / row.effectiveMass;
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
                takeVelocity(a, row.axis * (lambda * a.inverseMass), row.responseA * lambda);
                addVelocity(b, row.axis * (lambda * b.inverseMass), row.responseB * lambda);
                return;
            }
            takeSpin(a, row.responseA * lambda);
            addSpin(b, row.responseB * lambda);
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
            takeVelocity(*joint.a, impulse * joint.a->inverseMass, joint.inverseInertiaA * glm::cross(joint.offsetA, impulse));
            addVelocity(*joint.b, impulse * joint.b->inverseMass, joint.inverseInertiaB * glm::cross(joint.offsetB, impulse));
        }

        // Solves S x = b for symmetric S from its lower triangle (mathematical row,column
        // indexing; GLM stores columns first) by L D L^T. Rejects nonfinite, nonpositive
        // or tiny pivots (<= 32 machine epsilons of the largest diagonal).
        bool solveLdlt(const glm::mat3 &S, glm::vec3 b, glm::vec3 &x) {
            const double s00 = S[0][0], s10 = S[0][1], s20 = S[0][2], s11 = S[1][1], s21 = S[1][2], s22 = S[2][2];
            const double scale = std::max({std::abs(s00), std::abs(s11), std::abs(s22)});
            if (!(scale > 0.0) || !std::isfinite(scale)) return false;
            const double tiny = 32.0 * std::numeric_limits<double>::epsilon() * scale;
            const double d0 = s00;
            if (!(d0 > tiny)) return false;
            const double l10 = s10 / d0, l20 = s20 / d0;
            const double d1 = s11 - l10 * l10 * d0;
            if (!(d1 > tiny)) return false;
            const double l21 = (s21 - l20 * l10 * d0) / d1;
            const double d2 = s22 - l20 * l20 * d0 - l21 * l21 * d1;
            if (!(d2 > tiny) || !std::isfinite(d2)) return false;
            const double y0 = b.x, y1 = b.y - l10 * y0, y2 = b.z - l20 * y0 - l21 * y1;
            const double z0 = y0 / d0, z1 = y1 / d1, z2 = y2 / d2;
            const double x2 = z2, x1 = z1 - l21 * x2, x0 = z0 - l10 * x1 - l20 * x2;
            if (!std::isfinite(x0) || !std::isfinite(x1) || !std::isfinite(x2)) return false;
            x = glm::vec3{static_cast<float>(x0), static_cast<float>(x1), static_cast<float>(x2)};
            return true;
        }

        // (I + h c M)^-1 b: the ordinary inverse, or LDL^T when selected and sound.
        glm::vec3 driveSolve(const SolverConstraint &joint, const glm::mat3 &mobility, float scale, glm::vec3 b) {
            if (joint.motorLdlt) {
                glm::vec3 x;
                if (solveLdlt(glm::mat3{1.0f} + mobility * scale, b, x)) {
                    ++experimentCounters().motorLdltSolves;
                    return x;
                }
                ++experimentCounters().motorLdltFallbacks;
            }
            return glm::inverse(glm::mat3{1.0f} + mobility * scale) * b;
        }

        void applyMotor(SolverConstraint &joint, float dt) {
            // The drive is a spring-damper solved implicitly: its force is the one
            // that holds after the velocity change it causes this substep. Applied
            // explicitly, damping overshoots and reverses sign every substep once
            // damping * dt exceeds twice the effective mass, which light bodies
            // (a hand, a foot, any limb about its own long axis) reach at ordinary
            // gains; the drive then chatters at its force and torque caps.
            const float response = joint.damping + joint.stiffness * dt;
            // A channel is solved only when it can produce an impulse: a response
            // (stiffness or damping) and a positive cap. An inactive channel's
            // impulse is exactly zero, so skipping it changes no velocity. The
            // linear solve runs first and the angular one reads its result.
            const bool responding = joint.damping != 0.0f || joint.stiffness != 0.0f;
            const bool linearActive = responding && joint.maxForce > 0.0f;
            const bool angularActive = responding && joint.maxTorque > 0.0f;
            joint.drivesSolved = static_cast<std::uint8_t>((linearActive ? 1 : 0) | (angularActive ? 2 : 0));
            joint.linearImpulse = glm::vec3{0.0f};
            joint.angularImpulse = glm::vec3{0.0f};
            if (!linearActive && !angularActive) return;
            const glm::mat3 &inverseInertiaA = joint.inverseInertiaA;
            const glm::mat3 &inverseInertiaB = joint.inverseInertiaB;
            const glm::vec3 offsetA = joint.offsetA, offsetB = joint.offsetB;
            if (linearActive) {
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
                driveSolve(joint, linearMobility, response * dt,
                           -joint.stiffness * (joint.error - desiredOffset) - response * velocity),
                joint.maxForce);
            const glm::vec3 impulse = force * dt;
            joint.linearImpulse = impulse;
            takeVelocity(*joint.a, impulse * joint.a->inverseMass, inverseInertiaA * glm::cross(offsetA, impulse));
            addVelocity(*joint.b, impulse * joint.b->inverseMass, inverseInertiaB * glm::cross(offsetB, impulse));
            }
            if (!angularActive) return;
            const glm::quat target = joint.frameA.rotation * joint.target.rotation;
            const glm::vec3 rotationError = angularError(target, joint.frameB.rotation);
            const glm::vec3 relativeAngular = joint.b->angularVelocity - joint.a->angularVelocity;
            const glm::mat3 angularMobility = inverseInertiaA + inverseInertiaB;
            const glm::vec3 torque = clampLength(
                driveSolve(joint, angularMobility, response * dt, joint.stiffness * rotationError - response * relativeAngular),
                joint.maxTorque);
            joint.angularImpulse = torque * dt;
            takeSpin(*joint.a, inverseInertiaA * joint.angularImpulse);
            addSpin(*joint.b, inverseInertiaB * joint.angularImpulse);
        }
    }

    namespace {
        // Entry (i, j) of A = J B J^T over the socket's three translation rows.
        float socketEntry(const SolverConstraint &joint, int i, int j) {
            const SolverConstraint::Row &first = joint.rows[i], &second = joint.rows[j];
            return (joint.a->inverseMass + joint.b->inverseMass) * glm::dot(first.axis, second.axis) +
                   glm::dot(first.angularA, second.responseA) + glm::dot(first.angularB, second.responseB);
        }

        // Triangular: keep A's lower triangle and the scalar diagonals. Block: factor A as
        // L D L^T with mathematical row,column indexing (never GLM's column-first indexing).
        void prepareSocketBlock(SolverConstraint &joint) {
            const double scale = std::max({std::abs(static_cast<double>(socketEntry(joint, 0, 0))),
                                           std::abs(static_cast<double>(socketEntry(joint, 1, 1))),
                                           std::abs(static_cast<double>(socketEntry(joint, 2, 2)))});
            const double tiny = 32.0 * std::numeric_limits<double>::epsilon() * scale;
            double s[3][3];
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 3; ++j) s[i][j] = socketEntry(joint, i, j);
            if (!(scale > 0.0) || !std::isfinite(scale)) {
                ++experimentCounters().socketFallbacks;
                return;
            }
            if (joint.socketStrategy == 1) {
                for (int i = 0; i < 3; ++i) {
                    if (!(joint.rows[i].effectiveMass > tiny)) {
                        ++experimentCounters().socketFallbacks;
                        return;
                    }
                    joint.socketDiagonal[i] = joint.rows[i].effectiveMass;
                }
                joint.socketFactor[0] = static_cast<float>(s[1][0]);
                joint.socketFactor[1] = static_cast<float>(s[2][0]);
                joint.socketFactor[2] = static_cast<float>(s[2][1]);
            } else {
                const double d0 = s[0][0];
                if (!(d0 > tiny)) { ++experimentCounters().socketFallbacks; return; }
                const double l10 = s[1][0] / d0, l20 = s[2][0] / d0;
                const double d1 = s[1][1] - l10 * l10 * d0;
                if (!(d1 > tiny)) { ++experimentCounters().socketFallbacks; return; }
                const double l21 = (s[2][1] - l20 * l10 * d0) / d1;
                const double d2 = s[2][2] - l20 * l20 * d0 - l21 * l21 * d1;
                if (!(d2 > tiny) || !std::isfinite(d2)) { ++experimentCounters().socketFallbacks; return; }
                joint.socketDiagonal[0] = static_cast<float>(d0);
                joint.socketDiagonal[1] = static_cast<float>(d1);
                joint.socketDiagonal[2] = static_cast<float>(d2);
                joint.socketFactor[0] = static_cast<float>(l10);
                joint.socketFactor[1] = static_cast<float>(l20);
                joint.socketFactor[2] = static_cast<float>(l21);
            }
            joint.socketReady = true;
            ++experimentCounters().socketsPrepared;
        }

        // One visit: read the velocities once, solve the 3x3, add B J^T x once.
        void solveSocket(SolverConstraint &joint) {
            RigidBody &a = *joint.a, &b = *joint.b;
            float rhs[3];
            for (int i = 0; i < 3; ++i) {
                const SolverConstraint::Row &row = joint.rows[i];
                const float relative = glm::dot(b.angularVelocity, row.angularB) - glm::dot(a.angularVelocity, row.angularA) +
                                       glm::dot(b.linearVelocity - a.linearVelocity, row.axis);
                rhs[i] = row.target - relative;
            }
            float x[3];
            const float *f = joint.socketFactor, *d = joint.socketDiagonal;
            if (joint.socketStrategy == 1) {
                x[0] = rhs[0] / d[0];
                x[1] = (rhs[1] - f[0] * x[0]) / d[1];
                x[2] = (rhs[2] - f[1] * x[0] - f[2] * x[1]) / d[2];
            } else {
                const float y1 = rhs[1] - f[0] * rhs[0];
                const float y2 = rhs[2] - f[1] * rhs[0] - f[2] * y1;
                const float z0 = rhs[0] / d[0], z1 = y1 / d[1], z2 = y2 / d[2];
                x[2] = z2;
                x[1] = z1 - f[2] * x[2];
                x[0] = z0 - f[0] * x[1] - f[1] * x[2];
            }
            for (int i = 0; i < 3; ++i) {
                const SolverConstraint::Row &row = joint.rows[i];
                joint.linearImpulse += row.axis * x[i];
                takeVelocity(a, row.axis * (x[i] * a.inverseMass), row.responseA * x[i]);
                addVelocity(b, row.axis * (x[i] * b.inverseMass), row.responseB * x[i]);
            }
        }
    }

    void prepareConstraint(SolverConstraint &joint, float dt,
                           const glm::mat3 &inertiaA, const glm::mat3 &inertiaB,
                           glm::vec3 centerA, glm::vec3 centerB) {
        joint.rowCount = 0;
        if (joint.broken) return;
        // A spring with no stiffness and no damping applies nothing (rigs use
        // them to mark body pairs that must not collide).
        if (joint.kind == ConstraintKind::Spring && joint.stiffness == 0.0f && joint.damping == 0.0f) return;
        joint.frameA = compose(joint.a->worldPose, joint.localA);
        joint.frameB = compose(joint.b->worldPose, joint.localB);
        joint.offsetA = joint.frameA.position - centerA;
        joint.offsetB = joint.frameB.position - centerB;
        joint.axes = glm::mat3_cast(joint.frameA.rotation);
        joint.error = joint.frameB.position - joint.frameA.position;
        joint.inverseInertiaA = inertiaA;
        joint.inverseInertiaB = inertiaB;
        if (joint.kind == ConstraintKind::Spring || joint.kind == ConstraintKind::Motor) return;

        const glm::mat3 &axes = joint.axes;
        for (int axis = 0; axis < 3; ++axis) {
            if (joint.kind == ConstraintKind::Prismatic && axis == 0) continue;
            addRow(joint, RowKind::Linear, axes[axis], -bias * glm::dot(joint.error, axes[axis]) / dt);
        }

        joint.socketReady = false;
        if (joint.kind == ConstraintKind::BallSocket && joint.socketStrategy != 0 && joint.rowCount == 3)
            prepareSocketBlock(joint);

        if (joint.kind == ConstraintKind::BallSocket && joint.limitsEnabled) {
            const glm::vec3 axisA = axes[0];
            const glm::vec3 axisB = joint.frameB.rotation * glm::vec3{1, 0, 0};
            const glm::vec3 cross = glm::cross(axisA, axisB);
            const float sine = glm::length(cross);
            const float cosine = glm::clamp(glm::dot(axisA, axisB), -1.0f, 1.0f);
            // s cos(max) - c sin(max) = sin(swing - max): clearly negative means inside the cone.
            const bool swingInside = joint.limitTrigReady && std::isfinite(sine) &&
                                     sine * joint.limitTrig[1] - cosine * joint.limitTrig[0] < -1e-5f;
            if (swingInside) ++experimentCounters().swingTestsSkipped;
            else if (joint.limitTest) ++experimentCounters().limitTestFallbacks;
            const float swing = swingInside ? 0.0f : std::atan2(sine, cosine);
            if (!swingInside && swing > joint.maxSwing) {
                // At 180 degrees the cross product is zero, but any perpendicular
                // axis can rotate the attachment back toward the allowed cone.
                const glm::vec3 correctionAxis = sine > 1e-6f ? cross / sine : axes[1];
                addRow(joint, RowKind::AngularAxis, correctionAxis, -bias * (swing - joint.maxSwing) / dt,
                       -unlimited, 0.0f, Accumulator::Swing);
            }
            bool twistInside = false;
            if (joint.limitTrigReady) {
                glm::quat relative = glm::conjugate(joint.frameA.rotation) * joint.frameB.rotation;
                if (relative.w < 0.0f) relative = -relative;
                // Above the lower bound and below the upper one, away from zero-length projections.
                const float k = std::sqrt(relative.x * relative.x + relative.w * relative.w);
                twistInside = std::isfinite(k) && k > 0.1f &&
                              relative.x * joint.limitTrig[3] - relative.w * joint.limitTrig[2] > 1e-5f &&
                              relative.x * joint.limitTrig[5] - relative.w * joint.limitTrig[4] < -1e-5f;
                if (twistInside) ++experimentCounters().twistTestsSkipped;
                else ++experimentCounters().limitTestFallbacks;
            }
            const float twist = twistInside ? 0.0f : hingeAngle(joint.frameA.rotation, joint.frameB.rotation);
            const bool lower = !twistInside && twist < joint.lowerLimit;
            const bool upper = !twistInside && twist > joint.upperLimit;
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
        std::uint8_t index = 0;
        if (joint.socketReady) {
            solveSocket(joint);
            index = 3;
        }
        for (; index < joint.rowCount; ++index)
            solveRow(joint, joint.rows[index]);
    }
}
