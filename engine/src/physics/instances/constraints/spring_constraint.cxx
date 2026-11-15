#include "engine/physics/instances/constraints/spring_constraint.hxx"

#include <cmath>
#include <stdexcept>
#include <utility>

namespace york::engine {
    SpringConstraint::SpringConstraint(std::string name)
        : Constraint{ConstraintKind::Spring, std::move(name)} {}

    void SpringConstraint::setSpring(float length, float stiffness, float damping, float maxForce) {
        if (!std::isfinite(length) || !std::isfinite(stiffness) || !std::isfinite(damping) ||
            length < 0.0f || stiffness < 0.0f || damping < 0.0f || std::isnan(maxForce) || maxForce < 0.0f)
            throw std::invalid_argument("invalid spring settings");
        restLength_ = length;
        stiffness_ = stiffness;
        damping_ = damping;
        maxForce_ = maxForce;
        ConstraintChanged.fire();
    }
}
