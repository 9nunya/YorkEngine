#ifndef YORK_ENGINE_FLUID_SOLVER_HXX
#define YORK_ENGINE_FLUID_SOLVER_HXX

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

#include <glm/glm.hpp>

// YorkFluid, tier 1: a position-based-fluid (PBF) particle solver. This is the
// dynamic, interactive liquid: blood, splashes, spills, spray, small transient
// pools. Large still water (ponds, rivers, oceans) is a height-field/spectral
// tier that settles into this one at the interaction boundary; it is not here.
//
// The solver owns its particles as a struct-of-arrays and is self-contained:
// it knows nothing of the rigid world except through an injected collision
// query, so it unit-tests without a World and later wires to Simulation.
namespace york::engine::fluid {
    // One liquid's bulk properties. Blood, water and mud differ by this data,
    // not by code. Mass is per particle; restDensity is what the density
    // constraint relaxes toward.
    struct FluidMaterial {
        float restDensity{1000.0f};   // kg/m^3 at rest sampling
        float particleMass{1.0f};     // kg; density is sum of neighbour masses * kernel
        float viscosity{0.05f};       // XSPH blend, 0 inviscid .. 1 very thick
        float drag{0.3f};             // linear velocity damping per second; lets
                                      // pools settle and models air/medium drag
        float cohesion{0.10f};        // surface-tension pull that beads droplets, 0..1
        glm::vec3 color{0.6f, 0.0f, 0.02f}; // used by the render tier, carried here
        float restitution{0.0f};      // bounce off solids, 0 sticks flat .. 1 elastic
        float friction{0.3f};         // tangential loss on contact, 0..1
        float adhesion{0.0f};         // 0..1: how much of a touching particle's pull away from
                                      // the surface is held back (blood clings to a face, water
                                      // runs off it)
    };

    // Tuning the material does not own: the smoothing radius sets who counts as
    // a neighbour and, with the material, the whole scale. particleRadius is the
    // collision/render size. Defaults sample a dam-break-scale liquid.
    struct FluidSettings {
        float smoothingRadius{0.10f}; // h, the kernel support
        float particleRadius{0.025f}; // half the rest spacing, for collisions
        glm::vec3 gravity{0.0f, -9.81f, 0.0f};
        unsigned solverIterations{4}; // density-constraint relaxations per step
        float relaxation{600.0f};     // CFM epsilon stabilising the constraint
        float maxSpeed{40.0f};        // clamp, so one bad step cannot explode
        float maxCorrectionSpeed{1.5f}; // m/s the density solve may add to a particle in a step
        std::uint32_t maxParticles{40000};
        float killBelowY{-1000.0f};   // particles under this are reaped (splatter cleanup)
        float lifetime{0.0f};         // seconds a particle lives (0 = until reaped otherwise)
        float impactSpeed{0.5f};      // m/s into a surface at first touch that is reported as an Impact
        // A particle that touches a solid is reported (if fast enough) and
        // then removed in the same step: rain, whose water is handed on to
        // whatever collects it (puddles) instead of pooling as particles.
        bool killOnImpact{false};
        // A particle that touches a fixed solid (SurfaceHit::fixed: a static
        // body, the terrain) leaves the simulation as a Deposit: the surface
        // layer (StainField) carries it from there, as a film on that
        // surface, instead of the solver keeping a puddle of particles.
        bool depositOnContact{false};
    };

    // A surface the fluid is penetrating: unit normal out of the solid and the
    // depth (>0) the point lies inside it. Returned by a CollisionQuery.
    struct SurfaceHit {
        glm::vec3 normal{0.0f, 1.0f, 0.0f};
        float depth{0.0f};
        // The solid's own velocity at that point: a moving surface carries
        // what touches it (a drop on a fist rides the fist).
        glm::vec3 velocity{0.0f};
        // Whose surface it is, opaque to the solver (the fluid service puts
        // the physics body handle here; 0 for terrain or nothing in particular).
        std::uint64_t body{0};
        // The solid never moves (a static body, the terrain): liquid on it
        // can be handed to the surface layer.
        bool fixed{false};
    };

    // A particle's first touch on a solid this step: where, the surface's
    // normal, and how fast it was going into it (relative to the surface).
    // What consumers stain, splat or sound from.
    struct Impact {
        glm::vec3 position{0.0f};
        glm::vec3 normal{0.0f, 1.0f, 0.0f};
        glm::vec3 velocity{0.0f};
        float speed{0.0f};
        std::uint64_t body{0}; // SurfaceHit::body of what it landed on
    };

    // A particle handed to the surface layer (FluidSettings::depositOnContact):
    // where it came to a fixed solid, that solid's normal, and how it was
    // moving when it got there.
    struct Deposit {
        glm::vec3 position{0.0f};
        glm::vec3 normal{0.0f, 1.0f, 0.0f};
        glm::vec3 velocity{0.0f};
        std::uint64_t body{0};
    };

    // Resolves a particle sphere against the solid world. Given the predicted
    // centre and the particle radius, returns the shallowest push-out, or none
    // when free. The fluid service backs this with Simulation sweep/overlap; the
    // solver ships only a ground plane by default.
    // Called from several threads at once when a ParallelFor is set: it must
    // only read shared state.
    using CollisionQuery = std::function<std::optional<SurfaceHit>(glm::vec3 center, float radius)>;

    // Runs work(begin, end) over [0, count) split into ranges, possibly in
    // parallel, returning when all are done (e.g. the physics Workers). The
    // solver gives each particle to exactly one range and every particle
    // writes only its own data, so results do not depend on the split.
    using ParallelFor = std::function<void(std::size_t count, const std::function<void(std::size_t, std::size_t)> &work)>;

    // A box of particles to seed, on a regular lattice at the rest spacing, each
    // starting with the same velocity. Returns how many actually fit the budget.
    struct EmitBox {
        glm::vec3 min{0.0f};
        glm::vec3 max{1.0f};
        glm::vec3 velocity{0.0f};
    };

    class FluidSolver {
    public:
        explicit FluidSolver(FluidSettings settings = {}, FluidMaterial material = {});

        [[nodiscard]] const FluidSettings &settings() const noexcept { return settings_; }
        [[nodiscard]] const FluidMaterial &material() const noexcept { return material_; }
        void setMaterial(FluidMaterial material) { material_ = material; }
        void setGravity(glm::vec3 gravity) { settings_.gravity = gravity; }
        // Live particles keep their state; the new radius and kernel apply
        // from the next step.
        void setSettings(FluidSettings settings) { settings_ = settings; }

        // Every query returning a hit pushes particles out of that solid. Null
        // clears it back to the built-in ground plane only.
        void setCollisionQuery(CollisionQuery query) { collide_ = std::move(query); }
        // A horizontal floor at y = height. Enabled by default at y = 0.
        void setGroundPlane(bool enabled, float height = 0.0f) { groundEnabled_ = enabled; groundHeight_ = height; }
        // Spreads each step's per-particle loops over threads; null runs them
        // on the calling thread. Same results either way.
        void setParallel(ParallelFor parallel) { parallel_ = std::move(parallel); }

        // Seed one particle; returns false if at the budget. Velocity optional.
        bool addParticle(glm::vec3 position, glm::vec3 velocity = glm::vec3{0.0f});
        // Fill a box on the rest lattice; returns the count added.
        std::size_t emit(const EmitBox &box);
        void clear();

        // Advance by dt. Internally substeps so a large frame dt stays stable.
        void step(float dt);

        [[nodiscard]] std::size_t particleCount() const noexcept { return positions_.size(); }
        [[nodiscard]] std::span<const glm::vec3> positions() const noexcept { return positions_; }
        [[nodiscard]] std::span<const glm::vec3> velocities() const noexcept { return velocities_; }
        // Measured density at each particle from the most recent step (diagnostics
        // and the render tier's surface thickness). Empty until the first step.
        [[nodiscard]] std::span<const float> densities() const noexcept { return densities_; }

        // First touches on solids during the most recent step() (all of its
        // substeps), in particle order.
        [[nodiscard]] std::span<const Impact> impacts() const noexcept { return impacts_; }
        // Particles that left for the surface layer during the most recent
        // step() (depositOnContact), in particle order.
        [[nodiscard]] std::span<const Deposit> deposits() const noexcept { return deposits_; }
        // Whether each particle is resting on or sliding over a solid.
        [[nodiscard]] bool touching(std::size_t index) const noexcept {
            return index < touching_.size() && touching_[index] != 0;
        }

        // Closest pair distance, for tests and for the pool-merge heuristic.
        [[nodiscard]] float minSpacing() const;

    private:
        void substep(float dt);
        void buildGrid();
        // Fills the CSR neighbour list from the grid, once per substep: all
        // particles within h of each other (excluding self). The constraint
        // iterations reuse it, so the grid is queried once, not per iteration.
        void buildNeighbours();
        [[nodiscard]] std::optional<SurfaceHit> querySolids(glm::vec3 center, float radius) const;
        void reap();
        void sortByCell();
        template <class Body>
        void forEach(std::size_t count, Body &&body) const;
        // One reusable scratch array per element type, for sortByCell.
        template <class Value>
        std::vector<Value> &scratchOf() {
            if constexpr (std::is_same_v<Value, glm::vec3>) return scratchVec3_;
            else if constexpr (std::is_same_v<Value, float>) return scratchFloat_;
            else if constexpr (std::is_same_v<Value, std::uint8_t>) return scratchByte_;
            else return scratchCell_;
        }

        FluidSettings settings_;
        FluidMaterial material_;
        CollisionQuery collide_;
        ParallelFor parallel_;
        bool groundEnabled_{true};
        float groundHeight_{0.0f};

        // Particle state, struct-of-arrays. positions_/velocities_ are the
        // committed state; predicted_ and the rest are per-step scratch.
        std::vector<glm::vec3> positions_;
        std::vector<glm::vec3> velocities_;
        std::vector<glm::vec3> predicted_;
        std::vector<glm::vec3> deltas_;
        std::vector<glm::vec3> start_;
        std::vector<float> densities_;
        std::vector<float> lambdas_;
        std::vector<float> ages_;
        std::vector<std::uint8_t> touching_;
        std::vector<Impact> impacts_;
        std::vector<Impact> arrivals_;
        std::vector<std::uint8_t> arrived_;
        std::vector<Deposit> deposits_;
        std::vector<Deposit> leaving_;
        std::vector<std::uint8_t> leaves_;
        std::vector<glm::vec3> smoothed_;
        std::vector<glm::vec3> scratchVec3_;
        std::vector<float> scratchFloat_;
        std::vector<std::uint8_t> scratchByte_;
        std::vector<glm::ivec3> scratchCell_;

        // Spatial hash over predicted positions, cell = h. A fixed bucket count
        // keyed by a hash of the integer cell: unbounded or coincident
        // coordinates can never explode the table, unlike a dense grid.
        std::vector<glm::ivec3> cells_;         // per-particle integer cell
        std::vector<std::int32_t> cellStart_;   // bucket offsets, size bucketCount_+1
        std::vector<std::int32_t> cellEntries_; // particle indices, grouped by bucket
        std::int32_t bucketCount_{0};
        // CSR neighbour list: particle i's neighbours are neighbourList_ in
        // [neighbourStart_[i], neighbourStart_[i+1]).
        std::vector<std::int32_t> neighbourStart_;
        std::vector<std::int32_t> neighbourList_;
    };
}

#endif // YORK_ENGINE_FLUID_SOLVER_HXX
