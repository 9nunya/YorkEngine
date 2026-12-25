#include "engine/physics/muscles.hxx"

#include <algorithm>
#include <cmath>

namespace york::engine::physics {
    namespace {
        constexpr glm::quat kIdentity{1.0f, 0.0f, 0.0f, 0.0f};
        constexpr glm::vec3 kUp{0.0f, 1.0f, 0.0f};
        constexpr glm::vec3 kBend{1.0f, 0.0f, 0.0f};

        glm::vec3 rotate(const glm::quat &q, const glm::vec3 v) {
            const glm::vec3 axis{q.x, q.y, q.z};
            return v + glm::cross(axis, glm::cross(axis, v) + v * q.w) * 2.0f;
        }
        glm::quat positiveW(const glm::quat &q) { return q.w < 0.0f ? -q : q; }

        glm::vec3 log(const glm::quat &given) {
            const glm::dquat q{positiveW(given)};
            const double s = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z);
            if (s < 1e-9) return glm::vec3{0.0f};
            return glm::vec3{glm::dvec3{q.x, q.y, q.z} * (2.0 * std::atan2(s, q.w) / s)};
        }
        glm::quat exp(const glm::vec3 v) {
            const double angle = glm::length(glm::dvec3{v});
            if (angle < 1e-9) return kIdentity;
            const double s = std::sin(angle * 0.5) / angle;
            return {static_cast<float>(std::cos(angle * 0.5)), static_cast<float>(v.x * s),
                    static_cast<float>(v.y * s), static_cast<float>(v.z * s)};
        }
        glm::vec3 clampLength(const glm::vec3 v, const double most) {
            const double length = glm::length(glm::dvec3{v});
            return length > most ? v * static_cast<float>(most / length) : v;
        }

        // A rotation as a bend about X and what is left, a swing across it.
        struct Split { double bend; glm::vec3 swing; };
        Split split(const glm::quat &given) {
            const glm::quat q = positiveW(glm::normalize(given));
            const double bend = 2.0 * std::atan2(static_cast<double>(q.x), static_cast<double>(q.w));
            return {bend, log(glm::conjugate(exp(kBend * static_cast<float>(bend))) * q)};
        }

        double inertiaAbout(const MuscleBone &bone, const glm::vec3 worldAxis) {
            const glm::dvec3 axis{rotate(glm::conjugate(bone.rotation), worldAxis)};
            return glm::dot(axis * axis, glm::dvec3{bone.inertia});
        }

        // How fast a torque would turn the bone if it were loose.
        glm::vec3 response(const MuscleBone &bone, const glm::vec3 torque) {
            if (!bone.dynamic) return glm::vec3{0.0f};
            return rotate(bone.rotation, rotate(glm::conjugate(bone.rotation), torque) / bone.inertia);
        }

        // The soft limit: a spring from where the joint is to the same pose with
        // whatever is inside a zone moved back to the zone's edge. A zone never
        // holds the target: its edge retreats ahead of one that nears the end.
        MuscleJoint::Command zone(const MuscleJoint &joint, const glm::quat &current) {
            const MuscleLimit &limit = joint.limit;
            const Split now = split(current), wanted = split(joint.target);
            // Not std::min of std::max: MSVC 19.52 for ARM64 gets that wrong here at /O2.
            const double low = std::clamp(wanted.bend, limit.lower, limit.lower + limit.lowerZone);
            const double high = std::clamp(wanted.bend, limit.upper - limit.upperZone, limit.upper);
            double depth = 0.0;
            if (now.bend < low) depth = (low - now.bend) / limit.lowerZone;
            else if (now.bend > high) depth = (now.bend - high) / limit.upperZone;
            double width = now.bend < low ? limit.lowerZone : limit.upperZone;

            glm::vec3 edgeSwing = now.swing;
            const double angle = glm::length(glm::dvec3{now.swing});
            if (angle > 1e-6) {
                const glm::vec3 direction = now.swing / static_cast<float>(angle);
                const double edge = std::clamp(static_cast<double>(glm::dot(wanted.swing, direction)),
                                               limit.swing - limit.swingZone, limit.swing);
                if (angle > edge) {
                    edgeSwing = direction * static_cast<float>(edge);
                    if (const double into = (angle - edge) / limit.swingZone; into > depth) {
                        depth = into;
                        width = limit.swingZone;
                    }
                }
            }
            if (depth <= 0.0) return {};
            const auto edgeBend = static_cast<float>(high < low ? low : std::clamp(now.bend, low, high));
            // stiffness * (depth * width) = strength * depth^2
            return {static_cast<float>(limit.strength * depth / width),
                    static_cast<float>(limit.damping * std::min(depth, 1.0)),
                    glm::normalize(exp(kBend * edgeBend) * exp(edgeSwing))};
        }
    }

    glm::vec3 drawnSpin(const MuscleBone &bone, const glm::vec3 angularVelocity, const double seconds) {
        const double pull = (1.0 - std::exp(-bone.spinRate * seconds)) * bone.spinHold;
        return angularVelocity + (bone.spin - angularVelocity) * static_cast<float>(pull);
    }

    void solveMuscles(MuscleRig &rig, const glm::vec3 gravity) {
        for (MuscleJoint &joint : rig.joints) {
            // Active or not: the goal is for a time, not for a number of solves.
            if (joint.goalTicks > 0) {
                joint.target = joint.goalTicks == 1 ? joint.goal
                    : glm::normalize(glm::slerp(joint.target, joint.goal, 1.0f / static_cast<float>(joint.goalTicks)));
                --joint.goalTicks;
            }
            if (!joint.active) continue;
            const MuscleBone &parent = rig.bones[joint.parent], &child = rig.bones[joint.child];
            const glm::quat frame = parent.rotation * joint.parentFrame;
            const glm::quat inverse = glm::conjugate(frame);
            const glm::quat current = inverse * (child.rotation * joint.childFrame);

            double stiffness = joint.stiffness, damping = joint.damping;
            if (joint.yield > 0.0) {
                stiffness *= 1.0 - joint.yield;
                damping *= std::sqrt(1.0 - joint.yield);
            }
            if (rig.compensate) {
                const glm::vec3 axis = rotate(frame, kBend);
                double mobility = 0.0;
                if (parent.dynamic) mobility += 1.0 / inertiaAbout(parent, axis);
                if (child.dynamic) mobility += 1.0 / inertiaAbout(child, axis);
                // Damping past the cap costs more strength than it is worth.
                damping = std::min(damping, std::max(0.0, rig.softest / std::max(mobility * rig.substep, 1e-9) -
                                                          stiffness * rig.substep));
            }
            joint.damped = damping;

            glm::quat target = joint.target;
            if (joint.loose) {
                const glm::vec3 up = rotate(inverse, kUp);
                target = exp(up * glm::dot(log(target * glm::conjugate(current)), up)) * current;
            }
            if (stiffness > 0.0) {
                glm::vec3 torque{0.0f};
                if (joint.torque) {
                    torque = *joint.torque;
                } else {
                    const glm::vec3 anchor = parent.position + rotate(parent.rotation, joint.anchor);
                    for (const std::uint32_t index : joint.carried) {
                        const MuscleBone &bone = rig.bones[index];
                        torque -= glm::cross(bone.position - anchor, gravity * static_cast<float>(bone.mass));
                    }
                }
                // The solver delivers (1 + M r dt)^-1 of what is asked, M the whole
                // inertia tensor: undone as a matrix, for a light bone gives way
                // far more about one axis than another.
                if (rig.compensate)
                    torque += (response(parent, torque) + response(child, torque)) *
                              static_cast<float>((damping + stiffness * rig.substep) * rig.substep);
                torque += joint.eased;
                target = exp(clampLength(rotate(inverse, torque) / static_cast<float>(stiffness), rig.leadMost)) * target;
            }
            joint.muscle = {static_cast<float>(stiffness), static_cast<float>(damping), glm::normalize(target)};
            joint.zone = zone(joint, current);
        }
    }
}
