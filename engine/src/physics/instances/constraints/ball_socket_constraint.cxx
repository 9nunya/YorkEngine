#include "engine/physics/instances/constraints/ball_socket_constraint.hxx"

#include <cmath>
#include <stdexcept>
#include <utility>

namespace york::engine {
    BallSocketConstraint::BallSocketConstraint(std::string name)
        : Constraint{ConstraintKind::BallSocket, std::move(name)} {}

    void BallSocketConstraint::setLimits(bool enabled, float maxSwing, float lowerTwist, float upperTwist) {
        constexpr float pi = 3.14159265358979323846f;
        if (!std::isfinite(maxSwing) || !std::isfinite(lowerTwist) || !std::isfinite(upperTwist) ||
            maxSwing < 0.0f || maxSwing > pi || lowerTwist < -pi || upperTwist > pi || lowerTwist > upperTwist)
            throw std::invalid_argument("invalid ball socket limits");
        limitsEnabled_ = enabled;
        maxSwing_ = maxSwing;
        lowerTwist_ = lowerTwist;
        upperTwist_ = upperTwist;
        ConstraintChanged.fire();
    }
}
