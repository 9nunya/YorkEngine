#ifndef YORK_ENGINE_PHYSICS_CONSTRAINTS_HINGE_CONSTRAINT_HXX
#define YORK_ENGINE_PHYSICS_CONSTRAINTS_HINGE_CONSTRAINT_HXX

#include "engine/physics/instances/constraints/constraint.hxx"

namespace york::engine {
    // Locks anchor positions and all rotation except attachment A's local X.
    class HingeConstraint final : public Constraint {
    public:
        explicit HingeConstraint(std::string name = "HingeConstraint");
        [[nodiscard]] bool motorEnabled() const noexcept { return motorEnabled_; }
        [[nodiscard]] float motorSpeed() const noexcept { return motorSpeed_; }
        [[nodiscard]] float maxTorque() const noexcept { return maxTorque_; }
        void setMotor(bool enabled, float speed, float maxTorque);
        [[nodiscard]] bool limitsEnabled() const noexcept { return limitsEnabled_; }
        [[nodiscard]] float lowerLimit() const noexcept { return lowerLimit_; }
        [[nodiscard]] float upperLimit() const noexcept { return upperLimit_; }
        // Angles are radians about attachment A's local X axis, in [-pi, pi].
        void setLimits(bool enabled, float lower, float upper);
    private:
        bool motorEnabled_{};
        float motorSpeed_{};
        float maxTorque_{};
        bool limitsEnabled_{};
        float lowerLimit_{};
        float upperLimit_{};
    };
}

#endif // YORK_ENGINE_PHYSICS_CONSTRAINTS_HINGE_CONSTRAINT_HXX
