#ifndef YORK_ENGINE_PHYSICS_CONSTRAINTS_PRISMATIC_CONSTRAINT_HXX
#define YORK_ENGINE_PHYSICS_CONSTRAINTS_PRISMATIC_CONSTRAINT_HXX

#include "engine/physics/instances/constraints/constraint.hxx"

namespace york::engine {
    // Allows translation along attachment A's local X; other motion is locked.
    class PrismaticConstraint final : public Constraint {
    public:
        explicit PrismaticConstraint(std::string name = "PrismaticConstraint");
        [[nodiscard]] bool limitsEnabled() const noexcept { return limitsEnabled_; }
        [[nodiscard]] float lowerLimit() const noexcept { return lowerLimit_; }
        [[nodiscard]] float upperLimit() const noexcept { return upperLimit_; }
        [[nodiscard]] bool motorEnabled() const noexcept { return motorEnabled_; }
        [[nodiscard]] float motorSpeed() const noexcept { return motorSpeed_; }
        [[nodiscard]] float maxForce() const noexcept { return maxForce_; }
        // Distances and speeds are measured along attachment A's local X axis.
        void setLimits(bool enabled, float lower, float upper);
        void setMotor(bool enabled, float speed, float maxForce);
    private:
        bool limitsEnabled_{};
        float lowerLimit_{};
        float upperLimit_{};
        bool motorEnabled_{};
        float motorSpeed_{};
        float maxForce_{};
    };
}

#endif // YORK_ENGINE_PHYSICS_CONSTRAINTS_PRISMATIC_CONSTRAINT_HXX
