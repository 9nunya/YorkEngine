#include "engine/physics/instances/physical_instance.hxx"

#include <utility>

namespace york::engine {
    PhysicalInstance::PhysicalInstance(InstanceType type, std::string name)
        : PositionalInstance{{ClassAttribute::PhysicalObject}, type, std::move(name)} {}

    physics::BodyDescription PhysicalInstance::physicsDescription() const {
        return {mode_, colliders_ ? *colliders_ : defaultColliders(),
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

    void PhysicalInstance::setContinuousCollision(bool enabled) {
        if (continuousCollision_ == enabled)
            return;
        auto description = physicsDescription();
        description.continuousCollision = enabled;
        physics::validate(description);
        continuousCollision_ = enabled;
        PhysicsChanged.fire();
    }

    void PhysicalInstance::defaultCollidersChanged() {
        if (usesDefaultColliders())
            PhysicsChanged.fire();
    }
}
