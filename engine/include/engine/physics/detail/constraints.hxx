#ifndef YORK_PHYSICS_DETAIL_CONSTRAINTS_HXX
#define YORK_PHYSICS_DETAIL_CONSTRAINTS_HXX

#include <cstdint>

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

        // Everything below is derived from body poses by prepareConstraint once
        // per substep: poses do not move during velocity iterations, so frames,
        // world inertia, row axes, effective masses and which limits are active
        // are the same for every iteration of that substep.
        enum class RowKind : std::uint8_t { Linear, Angular, LinearAxis, AngularAxis };
        enum class Accumulator : std::uint8_t { None, Limit, Swing, Motor };
        // One scalar row in Jacobian form: the relative velocity it measures is
        // dot(vB - vA, axis) + dot(wB, angularB) - dot(wA, angularA) (linear
        // rows; angular rows use only the angular terms), and an impulse
        // lambda changes wA by -responseA * lambda and wB by +responseB * lambda.
        struct Row {
            glm::vec3 axis{};
            glm::vec3 angularA{};
            glm::vec3 angularB{};
            glm::vec3 responseA{};
            glm::vec3 responseB{};
            float effectiveMass{}; // inverse effective mass along the axis
            float target{};
            float minimum{};
            float maximum{};
            RowKind kind{};
            Accumulator accumulator{};
        };
        PFrame frameA{};
        PFrame frameB{};
        glm::vec3 offsetA{};
        glm::vec3 offsetB{};
        glm::vec3 error{};
        glm::mat3 axes{1.0f};
        glm::mat3 inverseInertiaA{0.0f};
        glm::mat3 inverseInertiaB{0.0f};
        Row rows[8]{};
        std::uint8_t rowCount{};
    };

    // Once per substep, after integration and before the first iteration.
    void prepareConstraint(SolverConstraint &constraint, float deltaTime,
                           const glm::mat3 &inertiaA, const glm::mat3 &inertiaB,
                           glm::vec3 centerA, glm::vec3 centerB);
    void solveConstraint(SolverConstraint &constraint, float deltaTime);
}

#endif // YORK_PHYSICS_DETAIL_CONSTRAINTS_HXX
