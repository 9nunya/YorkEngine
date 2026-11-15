#ifndef YORK_ENGINE_PHYSICS_CONSTRAINTS_CONSTRAINT_HXX
#define YORK_ENGINE_PHYSICS_CONSTRAINTS_CONSTRAINT_HXX

#include <limits>
#include <string>

#include "engine/core/instance.hxx"

namespace york::engine {
    class Attachment;

    enum class ConstraintKind { Weld, BallSocket, Hinge, Spring, Motor, Prismatic };

    // Attachments are non-owning; destroying one clears its slot. An enabled
    // constraint participates only when both endpoints are in the Simulation's
    // World and resolve to distinct live PhysicalInstances. Static and kinematic
    // endpoints are valid. Local frames use attachment world transforms relative
    // to their owning bodies; lengths are meters and angles are radians.
    //
    // The solver uses iterative velocity impulses and is approximate. Breaking
    // compares the sum of substep linear/angular impulse magnitudes over a fixed
    // tick, divided by the fixed timestep, against force (N) / torque (N m)
    // thresholds. This is a tick-average load estimate, not instantaneous peak
    // force. Broken fires after solving and disables the constraint before listeners
    // run. Infinity disables a break threshold.
    class Constraint : public Instance {
    public:
        ~Constraint() override;
        [[nodiscard]] ConstraintKind kind() const noexcept { return kind_; }
        [[nodiscard]] Attachment *attachmentA() const noexcept { return attachmentA_; }
        [[nodiscard]] Attachment *attachmentB() const noexcept { return attachmentB_; }
        [[nodiscard]] bool enabled() const noexcept { return enabled_; }
        [[nodiscard]] bool collideConnected() const noexcept { return collideConnected_; }
        [[nodiscard]] float breakForce() const noexcept { return breakForce_; }
        [[nodiscard]] float breakTorque() const noexcept { return breakTorque_; }
        void setAttachments(Attachment *a, Attachment *b);
        void setEnabled(bool enabled);
        void setCollideConnected(bool enabled);
        void setBreakThresholds(float force, float torque);
        Event<> ConstraintChanged;
        Event<> Broken;

    protected:
        explicit Constraint(ConstraintKind kind, std::string name);

    private:
        ConstraintKind kind_;
        Attachment *attachmentA_{};
        Attachment *attachmentB_{};
        bool enabled_{true};
        bool collideConnected_{};
        float breakForce_{std::numeric_limits<float>::infinity()};
        float breakTorque_{std::numeric_limits<float>::infinity()};
        Event<Instance *>::Connection destroyA_;
        Event<Instance *>::Connection destroyB_;
    };
}

#endif // YORK_ENGINE_PHYSICS_CONSTRAINTS_CONSTRAINT_HXX
