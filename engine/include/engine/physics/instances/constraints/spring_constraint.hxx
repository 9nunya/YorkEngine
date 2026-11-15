#ifndef YORK_ENGINE_PHYSICS_CONSTRAINTS_SPRING_CONSTRAINT_HXX
#define YORK_ENGINE_PHYSICS_CONSTRAINTS_SPRING_CONSTRAINT_HXX

#include <limits>

#include "engine/physics/instances/constraints/constraint.hxx"

namespace york::engine {
    // A distance spring applies F = -stiffness * extension - damping * speed,
    // capped by maxForce; defaults are 1 m, 10 N/m, 1 N s/m and unlimited force.
    class SpringConstraint final : public Constraint {
    public:
        explicit SpringConstraint(std::string name = "SpringConstraint");
        [[nodiscard]] float restLength() const noexcept { return restLength_; }
        [[nodiscard]] float stiffness() const noexcept { return stiffness_; }
        [[nodiscard]] float damping() const noexcept { return damping_; }
        [[nodiscard]] float maxForce() const noexcept { return maxForce_; }
        void setSpring(float restLength, float stiffness, float damping, float maxForce);
    private:
        float restLength_{1.0f};
        float stiffness_{10.0f};
        float damping_{1.0f};
        float maxForce_{std::numeric_limits<float>::infinity()};
    };
}

#endif // YORK_ENGINE_PHYSICS_CONSTRAINTS_SPRING_CONSTRAINT_HXX
