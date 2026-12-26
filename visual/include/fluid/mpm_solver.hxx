#ifndef YORK_FLUID_MPM_SOLVER_HXX
#define YORK_FLUID_MPM_SOLVER_HXX

#include <array>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include "compute/context.hxx"
#include "compute/primitives.hxx"
#include "compute/readback.hxx"

// YorkFluid's liquid solver: MLS-MPM (moving least squares material point
// method, Hu et al. 2018) with APIC transfers on the GPU, on a sparse grid
// of 4x4x4-cell blocks in a hash rebuilt each frame. Particles carry
// a material (density, viscosity, yield stress, surface tension, bulk and
// shear stiffness); colliders and a container box bound them; impacts and
// the reaction impulse on each collider come back through a Readback. All
// GPU work is recorded into the caller's command buffer (record()), or run
// synchronously for tools and tests (step()). Shaders: shaders/mpm.
//
// Spray tier: droplets finer than a particle (0.3-3 mm, SprayDrop; up to
// Settings::sprayCapacity) fly after the bulk substeps each frame with air
// drag (quadratic and Stokes), swept against the colliders. Two drops whose
// paths meet within the frame (swept closest approach) merge into one at
// their centre of mass, volume and momentum kept (volumes are whole units of
// kSprayVolumeUnit, so the sum is exact). A drop entering the bulk is
// absorbed: retire() adds its volume to a per-material reservoir that emits
// a bulk particle wherever a whole particle's worth has fallen in
// (sprayReservoir()). A drop striking a solid leaves as an Impact of kind
// kSprayDeposit (where, the normal, the speed into it, its volume). With a
// material's bit in StepParams::sprayMask, a lone, fast bulk particle of a
// thin liquid breaks up into Settings::dropsPerParticle drops of its volume.
// The drops are drawn from sprayParticles() with drawCommands() entry
// kSprayDraws + m (render::FluidDraw::spray). Kernels: spray_keys, then the
// radix sort by cell, spray_gather, spray_pair, spray_step.
//
// Determinism: the same inputs give bit-identical particles. Grid sums are
// fixed-point int32 atomics (order-independent), the per-frame compaction is
// a stable radix sort, and every other value is computed by one thread.
// Only the order of impact records varies between runs.
//
// Integration (a renderer or the engine, one solver per world):
//   each frame   emit() / removeOutside() as needed, then record(cmd,
//                params) into a command buffer the Context's frame has
//                begun (Context::beginFrame), before the passes that draw
//                the liquid (the shadow pass included). record() ends with
//                a barrier making renderParticles() and drawCommands()
//                visible to compute (the fluid renderer's anisotropy
//                pre-pass), vertex shaders and indirect draws later on the
//                same queue.
//   per material bind renderParticles() as the fluid renderer's particle
//                storage buffer (render::FluidParticle layout) and draw the
//                run of material m: drawCommands() entry m on the GPU (this
//                frame's), or Report::materials[m] on the CPU (one to two
//                frames late: emission and removal shift later runs, so a
//                CPU-side range is exact only for a single material or once
//                counts settle).
//   once done    retire(frame) when the frame's fence signals, then
//                takeReport() for impacts, collider impulses and counts.
// record() also starts with a barrier after earlier compute, vertex-shader
// and indirect-draw work on the queue, so this frame's writes never race
// the previous frame's reads. Both barriers assume one queue for the solver
// and the renderer; another queue needs the caller's own semaphores.
namespace york::fluid {
    // A liquid's physical properties. Real-world values work; see the presets.
    struct Material {
        float density{1000.0f};       // kg/m^3 (at most 4000)
        float viscosity{0.001f};      // Pa*s; the consistency K (Pa*s^n) when flowIndex != 1
        float flowIndex{1.0f};        // Herschel-Bulkley n: 1 Newtonian, < 1 shear thinning
        float yieldStress{0.0f};      // Pa: below it the material does not flow
        float bulkModulus{50000.0f};  // Pa: Tait stiffness (gamma 7), sound speed sqrt(K / rho)
        float tensileStrength{20.0f}; // Pa: the most negative pressure (cohesion)
        float surfaceTension{0.072f}; // N/m
        float shearModulus{0.0f};     // Pa: elasticity of a gel; 0 for liquids
        float fractureStretch{0.0f};  // >1: use finite-strain elasticity and release stress after rupture

        // Water, 1000 kg/m^3, 0.001 Pa*s.
        [[nodiscard]] static Material water();
        // Blood, 1060 kg/m^3; viscosity 0.02 Pa*s (5x real) so it reads as
        // thicker than water at a 1.5 cm grid, where numerical diffusion
        // dominates anything thinner.
        [[nodiscard]] static Material blood();
        // Honey, 1420 kg/m^3, 10 Pa*s.
        [[nodiscard]] static Material honey();
        // Gelatin: a finite-strain gel (4 kPa) that can stretch and recover.
        [[nodiscard]] static Material gelatin();
    };

    // One particle to add (emit()).
    struct EmitParticle {
        glm::vec3 position{0.0f};
        uint32_t material{0};
        glm::vec3 velocity{0.0f};
        float lifetime{0.0f}; // seconds; <= 0 lives until removed
    };
    static_assert(sizeof(EmitParticle) == 32);

    // One drop of spray to add (emitSpray()): the fine tier the bulk's 7.5 mm
    // particles cannot resolve (mist, arterial spray, the droplets a splash
    // crown sheds), 0.3-3 mm across. Each drop flies on its own with air
    // drag, merges with drops of the same liquid it meets in the air, is
    // absorbed into the bulk when it falls into it, and becomes a deposit
    // (an Impact, kind kSprayDeposit) where it strikes a solid.
    struct SprayDrop {
        glm::vec3 position{0.0f};
        float diameter{0.001f}; // m
        glm::vec3 velocity{0.0f};
        uint32_t material{0};
        // Drops of one group (non-zero) never merge with each other: they
        // leave one place together (one emit, one broken-up particle) and
        // would otherwise fuse back at once.
        uint32_t group{0};
    };

    // Hull: a convex solid given as the half-spaces it lies inside (Collider::hull),
    // the shape of a skinned limb's own skin.
    enum class ColliderShape : uint32_t { Sphere = 0, Box = 1, Capsule = 2, Plane = 3, Hull = 4 };

    // A solid the liquid cannot enter: static or moving (kinematic).
    struct Collider {
        ColliderShape shape{ColliderShape::Sphere};
        glm::vec3 position{0.0f};
        glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
        // Sphere: x radius. Box: half extents. Capsule: x radius, y half the
        // length of its core segment (along local +Y). Plane: unused; the
        // plane passes through position, its normal is local +Y. Hull: x the
        // radius of a sphere about position that holds it.
        glm::vec3 extents{0.5f};
        glm::vec3 velocity{0.0f};        // m/s
        glm::vec3 angularVelocity{0.0f}; // rad/s about position
        // Coulomb coefficient. Liquids take their wall drag from viscosity
        // (no-slip wall shear); friction adds dry friction on top.
        float friction{0.0f};
        float stickiness{0.0f};          // 0 slides off and separates, 1 holds the liquid (no slip, no separation)
        // A settled film on it may be absorbed (StepParams::absorbMask): the
        // caller has a surface layer to put it in. The container's walls always may.
        bool absorbs{false};
        // What it absorbs goes to the surface layer (fluid/surface_layer.hxx,
        // read on the GPU from the report) when it faces up; false: the
        // caller takes it from the report (a MeshPart's stain texture).
        bool toLayer{true};
        // Hull: the planes (xyz unit normal, w offset) of its faces in the
        // collider's own frame; a point is inside where dot(n, p) < w for all
        // of them. At most MpmSolver::kMaxHullPlanes in all of a frame's
        // colliders (a hull that no longer fits is left out).
        std::vector<glm::vec4> hull;
        // Liquid sliding over it leaves smears (Impact::kSmear): a body
        // whose surface takes stains (a MeshPart's stain texture).
        bool smears{false};
    };

    // An axis-aligned box the liquid stays inside, each wall optional.
    struct Container {
        static constexpr uint32_t kAllWalls = 0x3F;
        static constexpr uint32_t kFloor = 1u << 2;
        bool enabled{false};
        glm::vec3 min{0.0f};
        glm::vec3 max{1.0f};
        uint32_t walls{kAllWalls}; // bits: -X, +X, -Y (floor), +Y, -Z, +Z
        float friction{0.0f}; // Coulomb, as Collider::friction
        float stickiness{0.0f};
    };

    struct StepParams {
        float dt{1.0f / 60.0f};
        glm::vec3 gravity{0.0f, -9.81f, 0.0f};
        // An AABB around the particles (the engine's): only where the grid
        // starts depends on it. The grid then reaches 4096 cells per axis
        // (61 m at the default cell size); particles stay inside that.
        glm::vec3 domainMin{-1.0f};
        glm::vec3 domainMax{1.0f};
        Container container{};
        std::span<const Collider> colliders{};
        // 0: chosen from the fastest particle (one frame late), the stiffest
        // material's sound speed and the viscous limit, at most maxSubsteps.
        uint32_t substeps{0};
        // Materials (bit per id) whose settled film is absorbed: a particle
        // resting on a static collider that absorbs (Collider::absorbs), slower than kAbsorbSpeed, in liquid
        // thinner than the grid resolves (a layer or two of particles) is
        // removed and reported as an absorbed Impact, for the caller's
        // surface layer (stains, puddles) to draw as a smooth film.
        uint32_t absorbMask{0};
        // Materials (bit per id) whose bulk breaks up into spray: a particle
        // of a thin liquid flying on its own (nothing else within about a
        // cell), touching nothing and fast enough for the air to shatter a
        // drop its size (Weber number rho_air v^2 d / sigma over 12, about
        // 8 m/s for blood or water at 7.5 mm particles; never under
        // Settings::breakupSpeed), leaves the bulk as
        // Settings::dropsPerParticle spray drops of the same total volume.
        // A detached drop the grid cannot resolve is drawn as one ellipsoid
        // and moves as one lump; as spray it flies, streaks and lands as the
        // millimetre droplets it really is.
        uint32_t sprayMask{0};
        // Open water that takes liquid (a WaterBody): a particle or spray drop
        // of a material in `waterMask` (bit per id) more than `waterDepth`
        // under a body's surface, over its footprint, leaves the solver as an
        // Impact of kind kWater with its volume (see shaders/mpm/water.glsl).
        // The surface is the plane level + slopeX (x - centre x) +
        // slopeZ (z - centre z).
        struct Water {
            glm::vec2 min{0.0f}; // x, z of the footprint
            glm::vec2 max{0.0f};
            float level{0.0f};   // at the footprint's centre
            float slopeX{0.0f};
            float slopeZ{0.0f};
        };
        static constexpr uint32_t kMaxWaters = 4;
        std::vector<Water> waters;
        uint32_t waterMask{0};
        float waterDepth{0.02f};
    };

    struct Impact {
        glm::vec3 position{0.0f};
        float speed{0.0f};  // normal approach speed (m/s)
        glm::vec3 normal{0.0f};
        float volume{0.0f}; // m^3
        uint32_t material{0};
        uint32_t collider{0}; // index in that frame's colliders, kContainer for the container walls
        uint32_t particle{0};
        // What it is:
        //   kStruck        the bulk striking a surface (the liquid stays)
        //   kFilm          not an impact but a settled particle absorbed into
        //                  the surface (StepParams::absorbMask); it is gone
        //                  from the solver
        //   kSprayDeposit  a spray drop that struck a surface and left the
        //                  solver there (its volume is the deposit's)
        uint32_t absorbed{0};
        static constexpr uint32_t kContainer = 0xFFFFFFFFu;
        static constexpr uint32_t kStruck = 0;
        static constexpr uint32_t kFilm = 1;
        static constexpr uint32_t kSprayDeposit = 2;
        //   kSmear         liquid sliding along a surface that takes stains
        //                  (Collider::smears) wetted a strip of it: its
        //                  volume is what the strip took off the particle
        //                  (the particle leaves when it has given all of its
        //                  own); the position is where the strip is
        static constexpr uint32_t kSmear = 4;
        //   kWater         liquid that went under the surface of open water
        //                  (StepParams::waters) and left the solver there:
        //                  `particle` is its volume in whole units of
        //                  kSprayVolumeUnit (exact), `volume` the same in m^3
        static constexpr uint32_t kWater = 5;
    };
    static_assert(sizeof(Impact) == 48);

    // The reaction on a collider over one frame (all its substeps).
    struct ColliderImpulse {
        glm::vec3 linear{0.0f};  // N*s
        glm::vec3 angular{0.0f}; // N*m*s about the collider centre
        bool invalid{false};    // clipped or overflowed fixed-point accumulation
    };

    struct MaterialRange {
        uint32_t first{0};
        uint32_t count{0};
    };

    // What one frame produced, read back without waiting on the GPU.
    struct Report {
        uint64_t frame{0};
        uint32_t particles{0};
        uint32_t activeBlocks{0}; // grid blocks the frame touched (all its substeps)
        uint32_t substeps{0};
        float maxSpeed{0.0f};
        uint32_t impactsDropped{0}; // impacts past maxImpacts
        uint32_t lostBlocks{0};     // block inserts the hash could not place (should stay 0)
        bool massOverflow{false};   // a node's fixed-point mass wrapped (should stay false)
        // The live particles' axis-aligned bounds after the frame (false
        // with no particle).
        bool hasBounds{false};
        glm::vec3 boundsMin{0.0f};
        glm::vec3 boundsMax{0.0f};
        std::vector<Impact> impacts;
        std::vector<ColliderImpulse> colliderImpulses; // one per collider of that frame
        // Runs in the render buffer (one to two frames late: draw from
        // drawCommands(), which is current).
        std::array<MaterialRange, 15> materials{};
        // The spray tier after the frame: live drops, per material, and what
        // the frame did with it (bulk particles broken up, drops merged in
        // the air, absorbed back into the bulk, deposited on solids). The
        // particles that broke up are still in `particles` (and their run)
        // until the next frame's compaction removes them.
        uint32_t sprayDrops{0};
        std::array<uint32_t, 15> sprayCounts{};
        uint32_t sprayBrokenUp{0};
        uint32_t sprayMerged{0};
        uint32_t sprayAbsorbed{0};
        uint32_t sprayDeposited{0};
        float sprayMaxSpeed{0.0f};
    };

    class MpmSolver {
    public:
        static constexpr uint32_t kMaxMaterials = 15;
        // Hull planes a frame's colliders may hold in all.
        static constexpr uint32_t kMaxHullPlanes = 2560;

        struct Settings {
            uint32_t capacity{65536};
            float cellSize{0.015f};      // m; particles are spaced half a cell (8 per cell)
            // 4x4x4-cell grid blocks (6 cm cubes at the default cell size)
            // a frame may touch, at half the hash's load: the hash holds
            // twice that, rounded up to a power of two, and each slot keeps
            // its 64 nodes in two grids, 2 KiB per slot (32 MiB here). 32k
            // particles of falling water touch ~350.
            uint32_t maxBlocks{8192};
            uint32_t maxColliders{128};
            uint32_t maxImpacts{4096};   // per frame (bulk impacts, absorbed films, spray deposits and absorptions)
            uint32_t maxSubsteps{40};
            // With at most this many particles (a fight's blood) and nothing
            // elastic among them, a frame takes no more than smallSubsteps:
            // the liquid is made as much softer as that needs. A puddle that
            // small has no depth to squash it, and a long frame must not cost
            // more steps and so make the next one longer still.
            uint32_t smallBody{256};
            uint32_t smallSubsteps{8};
            float cfl{1.0f};             // cells a sound wave or particle crosses per substep
            float viscousSafety{0.5f};   // of the explicit viscous limit rho h^2 / (6 dt)
            float maxSpeed{30.0f};       // m/s, particles are clamped to it
            float impactSpeed{1.0f};     // m/s normal speed that records an impact
            float radiusScale{1.0f};     // drawn radius over the particle's volume-equivalent radius
            // The spray tier (SprayDrop): drops it holds, bulk particles
            // that may break up per frame (StepParams::sprayMask), into how
            // many drops each (32: 2.9 mm drops from a 7.5 mm particle), and
            // the speed a detached particle needs to break up.
            uint32_t sprayCapacity{131072};
            uint32_t maxBreakups{512};
            uint32_t dropsPerParticle{32};
            float breakupSpeed{0.0f};    // m/s: break-up never slower (0: the Weber criterion alone)
        };
        // Spray volume is counted in whole units of this (m^3), so merges,
        // break-ups and deposits conserve it exactly.
        static constexpr double kSprayVolumeUnit = 1.0e-15;
        // drawCommands() entry of the spray of material m: kSprayDraws + m.
        static constexpr uint32_t kSprayDraws = 16;

        MpmSolver(compute::Context &context, Settings settings);
        explicit MpmSolver(compute::Context &context) : MpmSolver{context, Settings{}} {}
        // The kernels it dispatches, its sort's included (Context::prewarm).
        [[nodiscard]] static std::vector<compute::KernelSpec> kernels();
        ~MpmSolver();
        MpmSolver(const MpmSolver &) = delete;
        MpmSolver &operator=(const MpmSolver &) = delete;

        // Registers a material; its id goes in EmitParticle::material.
        uint32_t addMaterial(const Material &material);
        void setMaterial(uint32_t id, const Material &material);
        [[nodiscard]] const std::vector<Material> &materials() const noexcept { return materials_; }

        // Particles added at the start of the next record(). Past capacity
        // they are dropped.
        void emit(std::span<const EmitParticle> particles);
        // Every particle outside [min, max] is removed in the next record().
        void removeOutside(glm::vec3 min, glm::vec3 max);
        // Every particle of the materials whose bit is set in `mask` is
        // removed in the next record(), except those emitted for it (so a
        // liquid can be cleared and poured again in one frame). Masks given
        // before one record() add up.
        void removeMaterials(uint32_t mask) noexcept { removeMask_ |= mask; }
        // Spray drops added at the start of the next record()'s spray step
        // (past sprayCapacity they are dropped). Removal (removeOutside,
        // removeMaterials) applies to spray as to the bulk.
        void emitSpray(std::span<const SprayDrop> drops);

        // Records one frame: emission, compaction and reorder, then the
        // substeps, then a copy of the report for Readback. Returns the
        // frame number; per-frame upload buffers are reused kSlots frames
        // later, so a frame must have finished (retire()) by then. Uses
        // Context::dispatch, so the caller has begun the Context's frame.
        // Synchronised on both ends for a renderer on the same queue (see
        // the top of this file).
        uint64_t record(vk::CommandBuffer commands, const StepParams &params);
        // Every frame up to `frame` has finished on the GPU.
        void retire(uint64_t frame);
        // record() + submitAndWait + retire(): for tools and tests.
        void step(const StepParams &params);

        // The newest finished report not taken yet.
        [[nodiscard]] std::optional<Report> takeReport();
        // GPU milliseconds per phase of the newest retired frame.
        [[nodiscard]] std::vector<std::pair<std::string, double>> timings();
        [[nodiscard]] bool timingSupported() const noexcept { return profiler_.supported(); }

        // The substeps record() would take for `params` now.
        [[nodiscard]] uint32_t substepsFor(const StepParams &params) const;
        // The fastest sound (m/s) the liquids may carry in a step of `dt`;
        // none with too much liquid to be softened (Settings::smallBody).
        [[nodiscard]] std::optional<float> softened(float dt) const;

        // ---- GPU outputs (valid after a frame's work has run) ----
        // render::FluidParticle per particle, 32 bytes: vec4 (world
        // position m, drawn radius m) and vec4 (world velocity m/s, 0). The
        // radius is Settings::radiusScale times the volume-equivalent
        // radius of the particle's current volume (J). Particles are
        // grouped by material, each material's run as in drawCommands();
        // the material is not stored per particle (the renderer draws each
        // run as its own liquid, with that liquid's colour and optics).
        // Past the live count the radius is 0. Bind as the fluid renderer's
        // particle storage buffer.
        [[nodiscard]] const compute::Buffer &renderParticles() const noexcept { return render_; }
        // VkDrawIndirectCommand per material slot (16 of them, 16-byte
        // stride; id m at m * 16) {6, count, 0, first}: one quad per
        // particle of material m's run (firstInstance needs
        // drawIndirectFirstInstance).
        // Entries kSprayDraws + m hold the spray of material m the same way,
        // indexing sprayParticles().
        [[nodiscard]] const compute::Buffer &drawCommands() const noexcept { return draws_; }
        // render::FluidParticle per spray drop, grouped by material as in
        // drawCommands() entries kSprayDraws + m: vec4 (position m, radius
        // m), vec4 (velocity m/s, 0). Past the live drops the radius is 0.
        [[nodiscard]] const compute::Buffer &sprayParticles() const noexcept { return sprayRender_; }
        // Upper bound on live spray drops.
        [[nodiscard]] uint32_t sprayBound() const noexcept { return sprayBound_; }
        // Spray absorbed into the bulk and not in it yet (m^3): what has
        // not made a whole bulk particle (it becomes one, where drops last
        // fell in, once a material's share reaches particleVolume()), and
        // whole particles waiting for the next record() to emit them.
        [[nodiscard]] double sprayReservoir() const noexcept;
        // Every live spray drop, read back now (waits for the GPU; tests).
        struct SprayState {
            glm::vec3 position{0.0f};
            double volume{0.0}; // m^3
            glm::vec3 velocity{0.0f};
            uint32_t material{0};
        };
        [[nodiscard]] std::vector<SprayState> downloadSpray();
        // Current particle state, by particle index: positions (xyz, mass)
        // and velocities (xyz, J).
        [[nodiscard]] const compute::Buffer &positions() const noexcept { return sets_[current_].positions; }
        [[nodiscard]] const compute::Buffer &velocities() const noexcept { return sets_[current_].velocities; }
        // Upper bound on live particles (exact once reports are current).
        [[nodiscard]] uint32_t particleBound() const noexcept { return bound_; }

        // The report buffer record() fills (uint words), for a consumer
        // recorded after it in the same command buffer (the surface layer):
        // word 4 holds this frame's impact count (it may pass maxImpacts),
        // the impacts (Impact layout, 12 words) start at word impactWords().
        [[nodiscard]] const compute::Buffer &reportBuffer() const noexcept { return report_; }
        [[nodiscard]] uint32_t impactWords() const noexcept { return kReportHeaderWords + 8u * settings_.maxColliders; }
        static constexpr uint32_t kReportHeaderWords = 96;

        [[nodiscard]] float cellSize() const noexcept { return settings_.cellSize; }
        [[nodiscard]] float particleSpacing() const noexcept { return 0.5f * settings_.cellSize; }
        [[nodiscard]] float particleVolume() const noexcept;
        [[nodiscard]] const Settings &settings() const noexcept { return settings_; }

    private:
        struct ParticleSet {
            compute::Buffer positions, velocities, affine, attributes, strain, surface;
        };
        struct FrameInfo {
            uint64_t frame{0};
            uint32_t emitted{0};
            uint32_t sprayEmitted{0};
            uint32_t substeps{0};
            uint32_t colliders{0};
        };

        struct SprayReservoir {
            uint64_t units{0};  // whole kSprayVolumeUnit
            double volume{0.0}; // m^3, the same
            glm::vec3 position{0.0f};
            glm::vec3 velocity{0.0f};
        };

        void recordSubstep(vk::CommandBuffer commands, float dt, uint32_t substep, bool last);
        void recordSpray(vk::CommandBuffer commands, uint32_t slot, uint32_t substeps, uint32_t count);
        // A bulk particle's volume in spray volume units.
        [[nodiscard]] uint32_t particleUnits() const noexcept;
        void writeParams(uint32_t slot, const StepParams &params, uint32_t emitted, glm::vec3 origin,
                         uint32_t sprayEmitted, float sprayCell);

        compute::Context &context_;
        Settings settings_;
        uint32_t tableSize_;
        std::vector<Material> materials_;

        ParticleSet sets_[2];
        uint32_t current_{0};
        compute::Buffer sortKeys_, sortValues_;
        compute::Buffer hashKeys_, blockSlots_;
        compute::Buffer grids_[2]; // fixed-point P2G target / node velocities, alternating by substep
        compute::Buffer report_, render_, draws_;
        compute::Buffer nearby_; // uvec4 per particle: the colliders in its reach this frame, a bit each
        std::vector<compute::Buffer> params_;  // one per frame slot
        std::vector<compute::Buffer> uploads_; // one per frame slot
        compute::RadixSort sort_;
        compute::Readback readback_;
        compute::Profiler profiler_;

        // The spray tier: the current drops (A: vec4 position and volume
        // units, vec4 velocity and meta), the sorted copy the step reads
        // (B), its sort, the (material, cell) ranges of B, each drop's merge
        // partner, the drawn drops, and a per-frame upload ring.
        compute::Buffer sprayPositions_, sprayVelocities_, sortedPositions_, sortedVelocities_;
        compute::Buffer sprayKeys_, sprayValues_, sprayCells_, sprayPartners_, sprayRender_;
        std::vector<compute::Buffer> sprayUploads_;
        compute::RadixSort spraySort_;
        std::vector<SprayDrop> pendingSpray_;
        uint32_t sprayBound_{0};
        float lastSprayMaxSpeed_{0.0f};
        uint32_t sprayMask_{0}; // the newest record()'s StepParams::sprayMask
        std::array<SprayReservoir, 15> reservoirs_{};
        uint32_t pendingSpawns_{0}; // bulk particles from the reservoirs in pending_

        std::vector<EmitParticle> pending_;
        float pendingSpeed_{0.0f};
        std::optional<std::pair<glm::vec3, glm::vec3>> removal_;
        uint32_t removeMask_{0};
        uint64_t frame_{0};
        uint64_t retired_{0};
        uint32_t bound_{0};
        float lastMaxSpeed_{0.0f};
        std::deque<FrameInfo> inFlight_;
        std::optional<Report> latest_;
        bool latestTaken_{true};
    };
}

#endif // YORK_FLUID_MPM_SOLVER_HXX
