#include "engine/physics/instances/physical_instance.hxx"

#include <utility>

namespace york::engine {
    PhysicalInstance::PhysicalInstance(InstanceType type, std::string name)
        : PositionalInstance{{ClassAttribute::PhysicalObject}, type, std::move(name)} {}

    physics::BodyDescription PhysicalInstance::physicsDescription() const {
        auto colliders = canCollide_ ? (colliders_ ? *colliders_ : defaultColliders()) : std::vector<physics::Collider>{};
        if (friction_)
            for (auto &collider : colliders)
                collider.material.friction = *friction_;
        if (collisionGroup_ != 0)
            for (auto &collider : colliders)
                collider.filter.group = collisionGroup_;
        if (collisionCategory_)
            for (auto &collider : colliders)
                collider.filter.category = *collisionCategory_;
        if (collisionMask_)
            for (auto &collider : colliders)
                collider.filter.mask = *collisionMask_;
        if (selfCollide_)
            for (auto &collider : colliders)
                collider.filter.selfCollide = true;
        return {mode_, std::move(colliders),
                mass_, linearDamping_, angularDamping_, continuousCollision_};
    }

    std::vector<physics::Collider> PhysicalInstance::defaultColliders() const {
        return {};
    }

    void PhysicalInstance::setBodyMode(physics::BodyMode mode) {
        if (mode_ == mode)
            return;
        auto description = physicsDescription();
        description.mode = mode;
        physics::validate(description);
        mode_ = mode;
        PhysicsChanged.fire();
    }

    void PhysicalInstance::setColliders(std::vector<physics::Collider> colliders) {
        auto description = physicsDescription();
        description.colliders = colliders;
        physics::validate(description);
        colliders_ = std::move(colliders);
        PhysicsChanged.fire();
    }

    void PhysicalInstance::useDefaultColliders() {
        if (!colliders_)
            return;
        auto description = physicsDescription();
        description.colliders = defaultColliders();
        physics::validate(description);
        colliders_.reset();
        PhysicsChanged.fire();
    }

    void PhysicalInstance::setMass(float mass) {
        auto description = physicsDescription();
        description.mass = mass;
        physics::validate(description);
        if (mass_ == mass)
            return;
        mass_ = mass;
        PhysicsChanged.fire();
    }

    void PhysicalInstance::setDamping(float linear, float angular) {
        auto description = physicsDescription();
        description.linearDamping = linear;
        description.angularDamping = angular;
        physics::validate(description);
        if (linearDamping_ == linear && angularDamping_ == angular)
            return;
        linearDamping_ = linear;
        angularDamping_ = angular;
        PhysicsChanged.fire();
    }

    void PhysicalInstance::setCanCollide(bool enabled) {
        if (canCollide_ == enabled) return;
        auto description = physicsDescription();
        description.colliders = enabled ? (colliders_ ? *colliders_ : defaultColliders()) : std::vector<physics::Collider>{};
        physics::validate(description);
        canCollide_ = enabled;
        PhysicsChanged.fire();
    }

    void PhysicalInstance::setContinuousCollision(bool enabled) {
        if (continuousCollision_ == enabled)
            return;
        auto description = physicsDescription();
        description.continuousCollision = enabled;
        physics::validate(description);
        continuousCollision_ = enabled;
        PhysicsChanged.fire();
    }

    void PhysicalInstance::setFriction(float friction) {
        if (friction_ && *friction_ == friction)
            return;
        auto description = physicsDescription();
        for (auto &collider : description.colliders)
            collider.material.friction = friction;
        physics::validate(description);
        friction_ = friction;
        PhysicsChanged.fire();
    }

    void PhysicalInstance::setCollisionGroup(std::uint32_t group) {
        if (collisionGroup_ == group)
            return;
        collisionGroup_ = group;
        PhysicsChanged.fire();
    }

    void PhysicalInstance::setCollisionCategory(std::uint32_t category) {
        if (collisionCategory_ && *collisionCategory_ == category)
            return;
        collisionCategory_ = category;
        PhysicsChanged.fire();
    }

    void PhysicalInstance::setCollisionMask(std::uint32_t mask) {
        if (collisionMask_ && *collisionMask_ == mask)
            return;
        collisionMask_ = mask;
        PhysicsChanged.fire();
    }

    void PhysicalInstance::setSelfCollide(bool enabled) {
        if (selfCollide_ == enabled)
            return;
        selfCollide_ = enabled;
        PhysicsChanged.fire();
    }

    void PhysicalInstance::defaultCollidersChanged() {
        if (usesDefaultColliders())
            PhysicsChanged.fire();
    }
}
