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
        void setCanCollide(bool enabled);
        [[nodiscard]] bool canCollide() const noexcept { return canCollide_; }
        // Whether liquid collides with this body's colliders. A figure whose
        // skinned MeshParts stand for its surface (the liquid collides with
        // each bone's skin hull) turns it off on the bone shapes of its
        // physics rig, which are not the skin.
        void setFluidCollide(bool enabled) noexcept { fluidCollide_ = enabled; }
        [[nodiscard]] bool fluidCollide() const noexcept { return fluidCollide_; }
        // Surface friction of every collider on this body, overriding each
        // collider's own material once set. A contact uses the geometric mean
        // of both sides, so two 0.5 surfaces give 0.5.
        void setFriction(float friction);
        // Collision group: bodies sharing the same non-zero group never collide
        // with one another (one figure's own parts, left free to overlap). Zero
        // collides normally.
        void setCollisionGroup(std::uint32_t group);
        [[nodiscard]] std::uint32_t collisionGroup() const noexcept { return collisionGroup_; }
        // Collision category/mask bits and self-collision opt-in. Two colliders
        // collide only if each one's category is in the other's mask. Within a
        // shared collision group, that pair test applies only when both sides
        // set self-collision; otherwise the group blocks them outright. Used to
        // give a figure selective self-collision (arm vs. torso, not vs. its own
        // adjacent bones).
        void setCollisionCategory(std::uint32_t category);
        void setCollisionMask(std::uint32_t mask);
        void setSelfCollide(bool enabled);
        [[nodiscard]] std::uint32_t collisionCategory() const noexcept { return collisionCategory_.value_or(1); }
        [[nodiscard]] std::uint32_t collisionMask() const noexcept { return collisionMask_.value_or(~std::uint32_t{0}); }
        [[nodiscard]] bool selfCollide() const noexcept { return selfCollide_; }
        // Authored values as last set; 0 mass means "derive from collider density".
        [[nodiscard]] float mass() const noexcept { return mass_; }
        [[nodiscard]] float friction() const noexcept { return friction_.value_or(physics::Material{}.friction); }
        [[nodiscard]] float linearDamping() const noexcept { return linearDamping_; }
        [[nodiscard]] float angularDamping() const noexcept { return angularDamping_; }
        [[nodiscard]] bool continuousCollision() const noexcept { return continuousCollision_; }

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
        std::optional<float> friction_;
        bool continuousCollision_{};
        bool canCollide_{true};
        bool fluidCollide_{true};
        std::uint32_t collisionGroup_{};
        std::optional<std::uint32_t> collisionCategory_;
        std::optional<std::uint32_t> collisionMask_;
        bool selfCollide_{false};
    };
}

#endif // YORK_ENGINE_PHYSICAL_INSTANCE_HXX
