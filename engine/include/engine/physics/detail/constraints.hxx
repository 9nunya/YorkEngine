#ifndef YORK_PHYSICS_DETAIL_CONSTRAINTS_HXX
#define YORK_PHYSICS_DETAIL_CONSTRAINTS_HXX

#include "engine/physics/bodies.hxx"
#include "engine/physics/instances/constraints/constraint.hxx"

namespace york::engine::physics::detail {
    struct SolverConstraint {
        RigidBody *a{};
        RigidBody *b{};
        PFrame localA{};
        PFrame localB{};
        ConstraintKind kind{};
        PFrame target{};
        float restLength{};
        float stiffness{};
        float damping{};
        float maxForce{};
        float maxTorque{};
        float motorSpeed{};
        bool motorEnabled{};
        bool limitsEnabled{};
        float lowerLimit{};
        float upperLimit{};
        float maxSwing{};
        bool collideConnected{};
        float breakForce{};
        float breakTorque{};
        glm::vec3 linearImpulse{};
        glm::vec3 angularImpulse{};
        float limitImpulse{};
        float swingImpulse{};
        float motorImpulse{};
        // Sum impulse magnitudes over the fixed tick for break-force measurement.
        float accumulatedLinearImpulse{};
        float accumulatedAngularImpulse{};
        bool forceApplied{};
        bool broken{};
    };

    void solveConstraint(SolverConstraint &constraint, float deltaTime);
}

#endif // YORK_PHYSICS_DETAIL_CONSTRAINTS_HXX
