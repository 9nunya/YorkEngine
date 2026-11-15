#include "engine/physics/instances/constraints/constraint.hxx"

#include <cmath>
#include <stdexcept>
#include <utility>

#include "engine/physics/instances/attachment.hxx"

namespace york::engine {
    namespace {
        bool nonnegative(float value) { return !std::isnan(value) && value >= 0.0f; }
    }

    Constraint::Constraint(ConstraintKind kind, std::string name)
        : Instance{{}, InstanceType::Nothing, std::move(name)}, kind_{kind} {}
    Constraint::~Constraint() { destroyA_.disconnect(); destroyB_.disconnect(); }

    void Constraint::setAttachments(Attachment *a, Attachment *b) {
        if ((a && (a->isDestroyed() || a->isDestroying())) ||
            (b && (b->isDestroyed() || b->isDestroying())) || (a && a == b))
            throw std::invalid_argument("invalid constraint attachments");
        if (attachmentA_ == a && attachmentB_ == b) return;
        destroyA_.disconnect();
        destroyB_.disconnect();
        attachmentA_ = a;
        attachmentB_ = b;
        if (a) destroyA_ = a->Destroying.connect([this](Instance *) {
            attachmentA_ = nullptr;
            ConstraintChanged.fire();
        });
        if (b) destroyB_ = b->Destroying.connect([this](Instance *) {
            attachmentB_ = nullptr;
            ConstraintChanged.fire();
        });
        ConstraintChanged.fire();
    }
    void Constraint::setEnabled(bool enabled) {
        if (enabled_ == enabled) return;
        enabled_ = enabled;
        ConstraintChanged.fire();
    }
    void Constraint::setCollideConnected(bool enabled) {
        if (collideConnected_ == enabled) return;
        collideConnected_ = enabled;
        ConstraintChanged.fire();
    }
    void Constraint::setBreakThresholds(float force, float torque) {
        if (!nonnegative(force) || !nonnegative(torque)) throw std::invalid_argument("invalid break thresholds");
        breakForce_ = force;
        breakTorque_ = torque;
        ConstraintChanged.fire();
    }
}
