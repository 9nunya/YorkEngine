#ifndef YORK_SIMULATION_HXX
#define YORK_SIMULATION_HXX

#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "engine/core/event.hxx"
#include "engine/physics/bodies.hxx"

namespace york::engine {
    class World;
    class PhysicalInstance;
}

namespace york::engine::physics {
    struct BodyHandle {
        std::uint64_t value{};
        explicit operator bool() const noexcept { return value != 0; }
        auto operator<=>(const BodyHandle &) const = default;
    };

    struct QueryFilter {
        std::uint32_t category{1};
        std::uint32_t mask{~std::uint32_t{0}};
        bool includeSensors{true};
        BodyHandle ignore{};
    };

    struct QueryHit {
        BodyHandle body{};
        std::size_t colliderIndex{};
        glm::vec3 point{};
        glm::vec3 normal{};
        float distance{};
    };

    struct ContactEvent {
        BodyHandle a{};
        BodyHandle b{};
        std::size_t colliderA{};
        std::size_t colliderB{};
        glm::vec3 point{};
        glm::vec3 normal{};
        bool sensor{};
    };

    struct SimulationDiagnostics {
        std::size_t bodies{};
        std::size_t candidatePairs{};
        std::size_t contactPoints{};
        // Active and broken constraints in the most recently completed fixed tick.
        std::size_t activeConstraints{};
        std::size_t brokenConstraints{};
        // Maximum violation of the joint's constrained translation/rotation.
        float maxAnchorError{};
        float maxAngularError{};
        float maxConstraintForce{};
        float maxConstraintTorque{};
        float maxPenetration{};
        double simulationMilliseconds{};
        double collisionMilliseconds{};
        double solverMilliseconds{};
    };

    struct SimulationSettings {
        glm::vec3 gravity{0.0f, -9.81f, 0.0f};
        float fixedTimeStep{1.0f / 300.0f};
        unsigned substeps{8};
        unsigned solverIterations{16};
        unsigned maxStepsPerFrame{16};
        // Includes the caller; one keeps the deterministic scalar reference path.
        unsigned workerCount{1};
        bool useSimd{true};
    };

    // Owns no Instances. Dynamic poses are written back after every fixed tick;
    // an explicit instance transform edit teleports any body, including dynamic.
    // Kinematic targets move over one fixed tick and are then written back.
    class Simulation {
    public:
        explicit Simulation(World &world, SimulationSettings settings = {});
        ~Simulation();
        Simulation(const Simulation &) = delete;
        Simulation &operator=(const Simulation &) = delete;

        [[nodiscard]] const SimulationSettings &settings() const noexcept;
        // Totals across substeps of the most recently completed fixed tick.
        [[nodiscard]] const SimulationDiagnostics &diagnostics() const noexcept;
        void setSettings(SimulationSettings settings);
        // Wakes every body so a gravity change applies immediately.
        void setGravity(glm::vec3 gravity);
        [[nodiscard]] glm::vec3 gravity() const noexcept;
        // Calling advance or step recursively from a simulation callback throws
        // std::logic_error; callbacks may change Instances for the next tick.
        void advance(float deltaSeconds);
        void step();
        [[nodiscard]] std::optional<BodyHandle> bodyFor(const PhysicalInstance &instance) const;
        [[nodiscard]] const RigidBody *body(BodyHandle handle) const noexcept;
        [[nodiscard]] std::size_t bodyCount() const noexcept;
        void setLinearVelocity(BodyHandle handle, glm::vec3 velocity);
        void setAngularVelocity(BodyHandle handle, glm::vec3 velocity);
        void setKinematicTarget(BodyHandle handle, PFrame target);
        void applyImpulse(BodyHandle handle, glm::vec3 impulse, glm::vec3 worldPoint);
        // Force persists for one fixed tick and is applied at the world-space point.
        void applyForce(BodyHandle handle, glm::vec3 force, glm::vec3 worldPoint);
        // Returns at most one hit per collider; distance is measured in world units.
        [[nodiscard]] std::vector<QueryHit> overlapSphere(glm::vec3 center, float radius,
                                                          QueryFilter filter = {}) const;
        [[nodiscard]] std::optional<QueryHit> rayCast(glm::vec3 origin, glm::vec3 direction,
                                                       float maxDistance, QueryFilter filter = {}) const;
        // Returns the first surface hit; initial overlaps have distance zero.
        [[nodiscard]] std::optional<QueryHit> sweepSphere(glm::vec3 center, float radius,
            glm::vec3 direction, float maxDistance, QueryFilter filter = {}) const;

        // Fired once per fixed tick, immediately before solving and after all
        // writeback/contact notifications respectively. Recursive stepping is rejected.
        Event<float> PreSimulation;
        Event<float> PostSimulation;

        // Events contain handles only; look up bodies again before using them, as
        // listeners may destroy instances during an earlier callback.
        Event<ContactEvent> ContactBegin;
        Event<ContactEvent> ContactPersist;
        Event<ContactEvent> ContactEnd;

    private:
        class Impl;
        std::unique_ptr<Impl> impl_;
    };
}

#endif // YORK_SIMULATION_HXX
