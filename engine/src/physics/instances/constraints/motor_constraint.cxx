#include "engine/physics/instances/constraints/motor_constraint.hxx"

#include <cmath>
#include <stdexcept>
#include <utility>

#include "engine/physics/instances/attachment.hxx"

namespace york::engine {
    MotorConstraint::MotorConstraint(std::string name)
        : Constraint{ConstraintKind::Motor, std::move(name)} {}

    void MotorConstraint::setTarget(PFrame target) {
        const auto &q = target.rotation;
        const float squaredLength = glm::dot(q, q);
        if (!std::isfinite(target.position.x) || !std::isfinite(target.position.y) ||
            !std::isfinite(target.position.z) || !std::isfinite(q.w) || !std::isfinite(q.x) ||
            !std::isfinite(q.y) || !std::isfinite(q.z) || !std::isfinite(squaredLength) || squaredLength <= 1e-12f)
            throw std::invalid_argument("invalid motor target");
        target.rotation = glm::normalize(target.rotation);
        target_ = target;
        ConstraintChanged.fire();
    }

    void MotorConstraint::setWorldRotation(glm::quat worldRotation) {
        const auto &q = worldRotation;
        const float squaredLength = glm::dot(q, q);
        if (!std::isfinite(q.w) || !std::isfinite(q.x) || !std::isfinite(q.y) ||
            !std::isfinite(q.z) || squaredLength <= 1e-12f)
            throw std::invalid_argument("invalid world rotation target");
        const Attachment *anchor = attachmentA();
        if (anchor == nullptr)
            throw std::invalid_argument("motor has no attachment A");
        // attachment A defines both the anchor and the orientation of the
        // relative target, so the conversion is an inverse rotation only. The
        // translation target stays zero to hold the two anchors together.
        PFrame target;
        target.rotation = glm::normalize(glm::conjugate(anchor->worldPFrame().rotation) *
                                         glm::normalize(worldRotation));
        setTarget(target);
    }

    void MotorConstraint::setLimits(float maxForce, float maxTorque) {
        if (std::isnan(maxForce) || maxForce < 0.0f || std::isnan(maxTorque) || maxTorque < 0.0f)
            throw std::invalid_argument("invalid motor limits");
        maxForce_ = maxForce;
        maxTorque_ = maxTorque;
        ConstraintChanged.fire();
    }

    void MotorConstraint::setResponse(float stiffness, float damping) {
        if (!std::isfinite(stiffness) || !std::isfinite(damping) || stiffness < 0.0f || damping < 0.0f)
            throw std::invalid_argument("invalid motor response");
        stiffness_ = stiffness;
        damping_ = damping;
        ConstraintChanged.fire();
    }
}
