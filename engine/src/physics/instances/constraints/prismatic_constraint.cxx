#include "engine/physics/instances/constraints/prismatic_constraint.hxx"

#include <cmath>
#include <stdexcept>
#include <utility>

namespace york::engine {
    PrismaticConstraint::PrismaticConstraint(std::string name)
        : Constraint{ConstraintKind::Prismatic, std::move(name)} {}

    void PrismaticConstraint::setLimits(bool enabled, float lower, float upper) {
        if (!std::isfinite(lower) || !std::isfinite(upper) || lower > upper)
            throw std::invalid_argument("invalid prismatic limits");
        limitsEnabled_ = enabled;
        lowerLimit_ = lower;
        upperLimit_ = upper;
        ConstraintChanged.fire();
    }

    void PrismaticConstraint::setMotor(bool enabled, float speed, float maxForce) {
        if (!std::isfinite(speed) || std::isnan(maxForce) || maxForce < 0.0f)
            throw std::invalid_argument("invalid prismatic motor");
        motorEnabled_ = enabled;
        motorSpeed_ = speed;
        maxForce_ = maxForce;
        ConstraintChanged.fire();
    }
}
