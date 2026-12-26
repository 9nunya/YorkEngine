#ifndef YORK_SIMULATION_HXX
#define YORK_SIMULATION_HXX

#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "engine/core/event.hxx"
#include "engine/physics/bodies.hxx"
#include "engine/physics/muscles.hxx"

namespace york::engine {
    class World;
    class PhysicalInstance;
    class MotorConstraint;
}

namespace york::engine::physics {
    struct BodyHandle {
        std::uint64_t value{};
        explicit operator bool() const noexcept { return value != 0; }
        auto operator<=>(const BodyHandle &) const = default;
    };

    struct MusclesHandle {
        std::uint64_t value{};
        explicit operator bool() const noexcept { return value != 0; }
        auto operator<=>(const MusclesHandle &) const = default;
    };

    struct QueryFilter {
        std::uint32_t category{1};
        std::uint32_t mask{~std::uint32_t{0}};
        bool includeSensors{true};
        BodyHandle ignore{};
        // Non-zero: skip every collider in this CollisionGroup (a figure's
        // own parts, all at once).
        std::uint32_t ignoreGroup{0};
    };

    struct QueryHit {
        BodyHandle body{};
        std::size_t colliderIndex{};
        glm::vec3 point{};
        glm::vec3 normal{};
        float distance{};
    };

    // The colliders near a region, gathered once so that many small spheres
    // (fluid particles) can be tested against a short list instead of every
    // body in the world. Poses and velocities are copied as of the gather.
    class ColliderProbe {
    public:
        struct Contact {
            glm::vec3 normal{0.0f, 1.0f, 0.0f}; // out of the solid, toward the sphere
            float depth{0.0f};                  // how far the sphere is inside it
            glm::vec3 velocity{0.0f};           // the solid's velocity at the contact
            BodyHandle body{};
            bool moving{false};                 // false: a static body that never moves
        };
        // One gathered collider: its body's pose (the collider's own
        // localPose is still to be applied), world bounds and motion.
        struct Entry {
            BodyHandle body{};
            Collider collider{};
            PFrame pose{};
            glm::vec3 minimum{0.0f};
            glm::vec3 maximum{0.0f};
            glm::vec3 linearVelocity{0.0f};
            glm::vec3 angularVelocity{0.0f};
            bool moving{false};
            bool dynamic{false};
            glm::vec3 centerOfMass{0.0f};
        };
        // The deepest penetration of the sphere into any gathered collider.
        [[nodiscard]] std::optional<Contact> deepest(glm::vec3 center, float radius) const;
        [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
        [[nodiscard]] std::span<const Entry> entries() const noexcept { return entries_; }

    private:
        friend class Simulation;
        std::vector<Entry> entries_;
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

    // One body pair's contact over the most recent fixed tick: the normal
    // impulse the solver applied, summed over every substep and contact point
    // (N s), at the impulse-weighted contact point. The normal points from A to B.
    struct ContactImpulse {
        BodyHandle a{};
        BodyHandle b{};
        glm::vec3 point{};
        glm::vec3 normal{};
        float normalImpulse{};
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
        // Motor drive channels actually solved over the most recent tick's substeps.
        std::size_t motorLinearSolves{};
        std::size_t motorAngularSolves{};
        // Times the tick had to recompute every static box and its broadphase.
        std::size_t staticRebuilds{};
        // Groups of joined and touching bodies that can be solved side by side
        // (the most in a substep); 0 when joints are solved on one thread.
        std::size_t islands{};
    };

    // Where ticks spend their time, summed since the start (milliseconds).
    struct SimulationCosts {
        double before{};     // PreSimulation listeners: the game's scripts
        double muscles{};    // figures driven by addMuscles
        double setup{};      // snapshots of bodies and joints
        double collision{};
        double solver{};
        double between{};    // the rest of the substeps: integration, joint bookkeeping
        double writeback{};  // sleeping, poses back to the Instances, contact events
        double after{};      // PostSimulation listeners
    };

    struct SimulationSettings {
        glm::vec3 gravity{0.0f, -9.81f, 0.0f};
        float fixedTimeStep{1.0f / 240.0f};
        unsigned substeps{2};
        unsigned solverIterations{2};
        unsigned maxStepsPerFrame{16};
        // Wall-clock seconds advance() may spend ticking in one call; 0 is no
        // limit. Past it, the time still owed is dropped and the world runs a
        // little slow for that frame instead of the frame running long, so a
        // heavy moment never drags the frame rate into a catch-up spiral.
        float frameBudgetSeconds{1.0f / 120.0f};
        // Includes the caller; one keeps the deterministic scalar reference path.
        unsigned workerCount{1};
        bool useSimd{true};
        // Whether diagnostics() reports joint errors, forces and motor solves. Working them
        // out goes over every joint once a substep, so a game leaves it off.
        bool measureJoints{true};
        // Numerical alternatives, all off by default: a comma-separated list such as
        // "reciprocal,contact-response". YORK_PHYSICS_EXPERIMENTS supplies it when this is empty.
        std::string experiments;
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
        // Simulated seconds per real second in advance(): below 1 is slow
        // motion, above 1 fast. Each fixed tick is unchanged; only how many
        // ticks a frame runs changes, so the physics stays identical.
        void setTimeScale(float scale);
        [[nodiscard]] float timeScale() const noexcept;
        // Body pairs in contact during the most recent fixed tick, with the
        // impulse that kept them apart; pairs below minimumImpulse are omitted.
        [[nodiscard]] std::vector<ContactImpulse> contactImpulses(float minimumImpulse = 0.0f) const;
        // Calling advance or step recursively from a simulation callback throws
        // std::logic_error; callbacks may change Instances for the next tick.
        void advance(float deltaSeconds);
        void step();
        // Since the start: the ticks run, and the time (s) given up because they took too long.
        [[nodiscard]] std::uint64_t ticksRun() const noexcept;
        [[nodiscard]] double timeDropped() const noexcept;
        [[nodiscard]] const SimulationCosts &costs() const noexcept;
        // Ticks and frames do not line up: at 120 frames a second one shows
        // two ticks of movement and the next three. showBetweenTicks puts the
        // moving Instances where they were part way through the last tick, by
        // the time still owed, for a frame to be drawn; showTicked puts them
        // back. The bodies themselves are untouched, and one that was moved by
        // hand since the tick stays where it was put.
        void showBetweenTicks();
        void showTicked();
        [[nodiscard]] std::optional<BodyHandle> bodyFor(const PhysicalInstance &instance) const;
        [[nodiscard]] PhysicalInstance *instance(BodyHandle handle) const noexcept;
        [[nodiscard]] const RigidBody *body(BodyHandle handle) const noexcept;
        [[nodiscard]] std::size_t bodyCount() const noexcept;
        [[nodiscard]] std::vector<glm::vec3> movingBodyPositions() const;
        void setLinearVelocity(BodyHandle handle, glm::vec3 velocity);
        void setAngularVelocity(BodyHandle handle, glm::vec3 velocity);
        // Moves a kinematic body to `target` over the next `ticks` fixed ticks, at one
        // speed. A new target, or posing the body, replaces what is left of the move.
        void setKinematicTarget(BodyHandle handle, PFrame target, unsigned ticks = 1);
        void applyImpulse(BodyHandle handle, glm::vec3 impulse, glm::vec3 worldPoint);
        // Delayed solver feedback in world axes; angular momentum is about the
        // centre of mass, not a point-force approximation. Ignores stale and
        // no-longer-dynamic handles.
        void applyReactionImpulse(BodyHandle handle, glm::vec3 linear, glm::vec3 angular);
        // Force persists for one fixed tick and is applied at the world-space point.
        void applyForce(BodyHandle handle, glm::vec3 force, glm::vec3 worldPoint);
        // Drives a figure's motors every tick, after PreSimulation, from where its
        // bones are then (solveMuscles). `parts` are the rig's bones and `motors` a
        // muscle and a zone for each of its joints, all in this World. A joint whose
        // part or motor is gone goes limp. Figures are worked out side by side.
        // Throws std::invalid_argument when the lists and the rig do not match.
        [[nodiscard]] MusclesHandle addMuscles(MuscleRig rig, std::span<PhysicalInstance *const> parts,
                                               std::span<const std::pair<MotorConstraint *, MotorConstraint *>> motors);
        void removeMuscles(MusclesHandle handle) noexcept;
        // To change what is asked of the joints; null once removed. Not to be kept.
        [[nodiscard]] MuscleRig *muscles(MusclesHandle handle) noexcept;
        // Disabled, a figure is limp and keeps what was asked of it.
        void setMusclesEnabled(MusclesHandle handle, bool enabled);
        // Returns at most one hit per collider; distance is measured in world units.
        [[nodiscard]] std::vector<QueryHit> overlapSphere(glm::vec3 center, float radius,
                                                          QueryFilter filter = {}) const;
        [[nodiscard]] std::optional<QueryHit> rayCast(glm::vec3 origin, glm::vec3 direction,
                                                       float maxDistance, QueryFilter filter = {}) const;
        // Casts one ray per origin along a common direction. out[i] receives exactly
        // what rayCast(origins[i], direction, maxDistance, filter) returns; movers
        // are gathered once for the union box. `out` must match `origins` in size.
        void rayCastBatch(std::span<const glm::vec3> origins, glm::vec3 direction, float maxDistance,
                          QueryFilter filter, std::span<std::optional<QueryHit>> out) const;
        // Every non-sensor collider (matching the filter) whose bounds touch
        // the box [minimum, maximum].
        [[nodiscard]] ColliderProbe probeRegion(glm::vec3 minimum, glm::vec3 maximum, QueryFilter filter = {},
                                                bool movingOnly = false) const;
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
