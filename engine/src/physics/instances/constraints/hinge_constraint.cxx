#include "engine/physics/instances/constraints/hinge_constraint.hxx"

#include <cmath>
#include <stdexcept>
#include <utility>

namespace york::engine {
    HingeConstraint::HingeConstraint(std::string name)
        : Constraint{ConstraintKind::Hinge, std::move(name)} {}

    void HingeConstraint::setMotor(bool enabled, float speed, float maxTorque) {
        if (!std::isfinite(speed) || std::isnan(maxTorque) || maxTorque < 0.0f)
            throw std::invalid_argument("invalid hinge motor");
        motorEnabled_ = enabled;
        motorSpeed_ = speed;
        maxTorque_ = maxTorque;
        ConstraintChanged.fire();
    }

    void HingeConstraint::setLimits(bool enabled, float lower, float upper) {
        constexpr float pi = 3.14159265358979323846f;
        if (!std::isfinite(lower) || !std::isfinite(upper) || lower > upper || lower < -pi || upper > pi)
            throw std::invalid_argument("invalid hinge limits");
        limitsEnabled_ = enabled;
        lowerLimit_ = lower;
        upperLimit_ = upper;
        ConstraintChanged.fire();
    }
}
