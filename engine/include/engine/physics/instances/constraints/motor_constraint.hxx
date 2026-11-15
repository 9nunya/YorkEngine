#ifndef YORK_ENGINE_PHYSICS_CONSTRAINTS_MOTOR_CONSTRAINT_HXX
#define YORK_ENGINE_PHYSICS_CONSTRAINTS_MOTOR_CONSTRAINT_HXX

#include "engine/math/pframe.hxx"
#include "engine/physics/instances/constraints/constraint.hxx"

namespace york::engine {
    // Tracks a target frame relative to attachment A using capped PD forces and
    // torques. Default gains are 100 / 20 and default caps are 100 N / 100 N m.
    class MotorConstraint final : public Constraint {
    public:
        explicit MotorConstraint(std::string name = "MotorConstraint");
        [[nodiscard]] const PFrame &target() const noexcept { return target_; }
        [[nodiscard]] float maxForce() const noexcept { return maxForce_; }
        [[nodiscard]] float maxTorque() const noexcept { return maxTorque_; }
        [[nodiscard]] float stiffness() const noexcept { return stiffness_; }
        [[nodiscard]] float damping() const noexcept { return damping_; }
        void setTarget(PFrame target);
        // Drives attachment B to the requested world orientation while keeping
        // the two joint anchors together. This is the IK-facing form of the
        // target and avoids requiring callers to invert attachment A's frame.
        void setWorldRotation(glm::quat worldRotation);
        void setLimits(float maxForce, float maxTorque);
        // Proportional and derivative gains for linear and angular target error.
        void setResponse(float stiffness, float damping);
    private:
        PFrame target_{};
        float maxForce_{100.0f};
        float maxTorque_{100.0f};
        float stiffness_{100.0f};
        float damping_{20.0f};
    };
}

#endif // YORK_ENGINE_PHYSICS_CONSTRAINTS_MOTOR_CONSTRAINT_HXX
