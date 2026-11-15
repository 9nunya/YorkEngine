#ifndef YORK_ENGINE_PHYSICAL_INSTANCE_HXX
#define YORK_ENGINE_PHYSICAL_INSTANCE_HXX

#include <optional>
#include <string>

#include "engine/core/positional_instance.hxx"
#include "engine/physics/bodies.hxx"

namespace york::engine {
    class PhysicalInstance : public PositionalInstance {
    public:
        explicit PhysicalInstance(InstanceType type = InstanceType::Nothing,
                                  std::string name = "PhysicalInstance");

        [[nodiscard]] physics::BodyDescription physicsDescription() const;
        [[nodiscard]] physics::BodyMode bodyMode() const noexcept { return mode_; }
        void setBodyMode(physics::BodyMode mode);
        void setColliders(std::vector<physics::Collider> colliders);
        void useDefaultColliders();
        void setMass(float mass);
        void setDamping(float linear, float angular);
        void setContinuousCollision(bool enabled);

        Event<> PhysicsChanged;

    protected:
        [[nodiscard]] virtual std::vector<physics::Collider> defaultColliders() const;
        [[nodiscard]] bool usesDefaultColliders() const noexcept { return !colliders_.has_value(); }
        void defaultCollidersChanged();

    private:
        physics::BodyMode mode_{physics::BodyMode::Static};
        std::optional<std::vector<physics::Collider>> colliders_;
        float mass_{};
        float linearDamping_{};
        float angularDamping_{};
        bool continuousCollision_{};
    };
}

#endif // YORK_ENGINE_PHYSICAL_INSTANCE_HXX
