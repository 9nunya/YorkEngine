#ifndef YORK_ENGINE_PHYSICS_CONSTRAINTS_BALL_SOCKET_CONSTRAINT_HXX
#define YORK_ENGINE_PHYSICS_CONSTRAINTS_BALL_SOCKET_CONSTRAINT_HXX

#include "engine/physics/instances/constraints/constraint.hxx"

namespace york::engine {
    // Locks anchor positions but allows rotation, optionally limited around X.
    class BallSocketConstraint final : public Constraint {
    public:
        explicit BallSocketConstraint(std::string name = "BallSocketConstraint");
        [[nodiscard]] bool limitsEnabled() const noexcept { return limitsEnabled_; }
        [[nodiscard]] float maxSwing() const noexcept { return maxSwing_; }
        [[nodiscard]] float lowerTwist() const noexcept { return lowerTwist_; }
        [[nodiscard]] float upperTwist() const noexcept { return upperTwist_; }
        // Swing is a cone around local X; twist is measured around that axis.
        void setLimits(bool enabled, float maxSwing, float lowerTwist, float upperTwist);
    private:
        bool limitsEnabled_{};
        float maxSwing_{};
        float lowerTwist_{};
        float upperTwist_{};
    };
}

#endif // YORK_ENGINE_PHYSICS_CONSTRAINTS_BALL_SOCKET_CONSTRAINT_HXX
