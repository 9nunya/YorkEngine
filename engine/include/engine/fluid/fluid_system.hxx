#ifndef YORK_ENGINE_FLUID_SYSTEM_HXX
#define YORK_ENGINE_FLUID_SYSTEM_HXX

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include <glm/glm.hpp>

#include "engine/core/event.hxx"
#include "engine/core/world/world.hxx"
#include "engine/fluid/fluid_material.hxx"
#include "engine/math/pframe.hxx"
#include "engine/physics/simulation.hxx"
#include "fluid/liquid_world.hxx"
#include "render/render_frame.hxx"

namespace york::render {
    class Device;
}
namespace york::compute {
    class Context;
}

namespace york::engine {
    class FluidInstance;
    class MeshPartInstance;
    class TerrainInstance;

    // The liquid of a World: every Fluid in it, simulated together on the
    // GPU (::york::fluid::LiquidWorld, an MLS-MPM solver) with one material slot per
    // Fluid (at most 15 at once), against the physics bodies near the liquid.
    //
    // Each frame it gathers what the Fluids asked for (emits, streams,
    // clears, their materials) and the solids round the liquid (Parts as
    // boxes, balls and capsules; MeshParts as the box round their mesh; the
    // terrain as the plane under the liquid's centre) into a LiquidFrame.
    // What the solver reports back, one to two frames later, becomes each
    // Fluid's Impacted events (`hit` resolved from the collider struck), its
    // particle count, MeshPart stains (Fluid.Stains) and wall runs. Reaction
    // impulses are applied to locally dynamic bodies when their report arrives.
    //
    // Liquid that settles thinner than a particle leaves the solver. On
    // fixed surfaces facing up it goes, on the GPU, into the surface layer
    // (fluid/surface_layer.hxx: pools and films, centred on the camera,
    // on the fixed ground and terrain gathered here); on walls into the
    // Fluid's WallRuns, which drain into the layer at the floor; on a
    // stainable MeshPart into its stain texture. A Fluid keeps its material
    // slot while the layer holds its liquid or residue, so its pools keep
    // their look; clearing or destroying it clears them.
    //
    // Two ways to run:
    //   rendered    an Engine with a renderer calls setRenderer(): takeFrame()
    //               hands each drawn frame's commands to the renderer, which
    //               steps the liquid before the frame's shadow pass and draws
    //               it straight from the solver's buffers; deliver() takes
    //               the reports back. When frames go undrawn (a host stepping
    //               the world without drawing it, `york test`), update()
    //               steps it through the renderer synchronously instead.
    //   standalone  (the default: a headless engine, a server, tests) its own
    //               headless GPU device, made when there is first liquid to
    //               simulate, stepped and waited for at kStandaloneRate after
    //               the physics ticks. With no GPU, emits are accepted and no
    //               liquid is simulated (gpuAvailable() false).
    // Time is the physics' simulated time (PostSimulation): slow motion slows
    // the liquid, a paused world holds it; one step advances at most
    // ::york::fluid::LiquidWorld::kMaxStep.
    class FluidSystem {
    public:
        static constexpr float kStandaloneRate = 60.0f; // steps per simulated second, standalone
        // Impacted events per Fluid per report at most (impacts are first
        // merged per collider and few-centimetre cell).
        static constexpr std::size_t kMaxEventsPerReport = 64;
        using StepNow = std::function<std::vector<::york::fluid::LiquidResult>(const ::york::fluid::LiquidFrame &)>;
        // Where the viewer is: the surface layer is finest round it.
        using Focus = std::function<std::optional<glm::vec3>()>;

        FluidSystem(World &world, physics::Simulation &simulation);
        ~FluidSystem();
        FluidSystem(const FluidSystem &) = delete;
        FluidSystem &operator=(const FluidSystem &) = delete;

        // Rendered mode: `stepNow` steps the renderer's liquid synchronously
        // and returns its results.
        void setRenderer(StepNow stepNow);
        void setFocus(Focus focus) { focus_ = std::move(focus); }
        // Open water (WaterSystem): where it is, for the solver to take liquid
        // that goes under its surface, and where that liquid goes (position,
        // volume in whole units of 1e-15 m^3: exact).
        using WaterRegions = std::function<std::vector<::york::fluid::StepParams::Water>()>;
        using WaterSink = std::function<void(glm::vec3 position, std::uint64_t units)>;
        void setWater(WaterRegions regions, WaterSink sink) {
            waterRegions_ = std::move(regions);
            waterSink_ = std::move(sink);
        }
        // Once a frame (Engine::step, after the physics): fires the events of
        // the reports delivered since, steps the wall runs, and in rendered
        // mode steps the liquid itself once two frames went undrawn.
        void update(float seconds);
        // Rendered mode: the frame's commands for the renderer (the time
        // banked since the last), or nothing when there is no liquid.
        [[nodiscard]] std::optional<::york::fluid::LiquidFrame> takeFrame();
        // Rendered mode: the renderer's finished reports (events fire in the
        // next update()).
        void deliver(std::vector<::york::fluid::LiquidResult> results);
        // Standalone: steps now if time is banked (PostSimulation calls this).
        void stepStandalone();
        // Appends, per Fluid with liquid or wall runs, how the renderer draws
        // it (its run of the GPU liquid and slot in the surface layer, its
        // look, its wall runs as decals). The decal spans borrow lists kept
        // here until the next build.
        void build(std::vector<render::FluidDraw> &draws);

        [[nodiscard]] const std::vector<FluidInstance *> &fluids() const noexcept { return fluids_; }
        [[nodiscard]] bool rendered() const noexcept { return static_cast<bool>(stepNow_); }
        // Standalone: a GPU device is simulating the liquid (false before the
        // first liquid and without a device).
        [[nodiscard]] bool gpuAvailable() const noexcept { return liquid_ != nullptr; }
        // Standalone: the GPU liquid itself (tests read its buffers), if any.
        [[nodiscard]] ::york::fluid::LiquidWorld *standaloneLiquid() noexcept { return liquid_.get(); }
        [[nodiscard]] compute::Context *standaloneContext() noexcept { return context_.get(); }
        // The material slot a Fluid has in the solver, if any.
        [[nodiscard]] std::optional<uint32_t> slotOf(const FluidInstance &fluid) const;
        // The colliders sent with the newest frame (tests, debugging).
        [[nodiscard]] const std::vector<::york::fluid::Collider> &lastColliders() const noexcept { return lastColliders_; }
        // The newest report taken (tests, the perf overlay).
        [[nodiscard]] const std::optional<::york::fluid::Report> &lastReport() const noexcept { return lastReport_; }
        // The surface layer's newest report (tests, the perf overlay).
        [[nodiscard]] const std::optional<::york::fluid::SurfaceReport> &lastSurfaceReport() const noexcept {
            return lastSurface_;
        }
        // The ground sent with the newest frame (tests, debugging).
        [[nodiscard]] const std::vector<::york::fluid::Ground> &lastGround() const noexcept { return ground_; }
        // Liquid drained from wall runs and not sent to the layer yet (m^3).
        [[nodiscard]] double pendingDrains() const noexcept;

    private:
        struct Owner {
            physics::BodyHandle body{};
            TerrainInstance *terrain{};
            bool moving{false};
            bool layer{false}; // its films facing up go to the surface layer (on the GPU)
            bool reacts{false};
            glm::vec3 centerToCollider{0.0f}; // world axes at submission
            MeshPartInstance *skin{};         // a skinned MeshPart's bone hull: what it stands for
        };
        struct Sent {
            uint64_t sequence{0};
            std::vector<Owner> owners;
            std::array<int, ::york::fluid::MpmSolver::kMaxMaterials> emitted{};
            std::array<int, ::york::fluid::MpmSolver::kMaxMaterials> sprayEmitted{};
            std::array<FluidInstance *, ::york::fluid::MpmSolver::kMaxMaterials> slots{};
            // The box round its emits (each a step's travel either way), if any:
            // solids are gathered round it until the frame's report is back.
            bool emits{false};
            glm::vec3 emitLow{0.0f}, emitHigh{0.0f};
        };

        void track(Instance &instance);
        void untrack(Instance &instance);
        // Builds the next frame's commands from the banked time (at most
        // kMaxStep of it is advanced).
        [[nodiscard]] ::york::fluid::LiquidFrame buildFrame();
        [[nodiscard]] bool hasLiquid() const;
        void gatherColliders(::york::fluid::LiquidFrame &frame, Sent &sent, glm::vec3 low, glm::vec3 high);
        // The fixed ground and terrain the surface layer lies on, over the box.
        void gatherGround(::york::fluid::LiquidFrame &frame, glm::vec3 low, glm::vec3 high);
        // The surface layer's report: which slots it holds liquid of.
        // The threads, skin runs and landing marks of every Fluid, `seconds` on.
        void stepThreads(float seconds);
        // The Fluid's slot, a free one taken for it if it has none.
        std::optional<uint32_t> claimSlot(FluidInstance &fluid);
        void processSurface(const ::york::fluid::SurfaceReport &report);
        // Frees the slots of Fluids with nothing left anywhere.
        void releaseIdle();
        // The terrain the layer lies on (heights shared until they change).
        [[nodiscard]] std::optional<::york::fluid::GroundTerrain> groundTerrain();
        void process(const ::york::fluid::LiquidResult &result);
        void ensureGpu();

        World &world_;
        physics::Simulation &simulation_;
        Event<Instance *, Instance *>::Connection added_;
        Event<Instance *, Instance *>::Connection removing_;
        Event<float>::Connection ticked_;
        std::vector<FluidInstance *> fluids_;
        std::vector<TerrainInstance *> terrains_;
        // Every MeshPart; the skinned ones that take stains collide with the
        // liquid as one convex hull per bone (gatherColliders).
        std::vector<MeshPartInstance *> meshes_;
        // A bone hull's last pose, for the velocity it moves its surface at.
        struct PoseSample {
            PFrame frame;
            double time{0.0};
            glm::vec3 linear{0.0f};
            glm::vec3 angular{0.0f};
        };
        std::map<std::pair<const MeshPartInstance *, uint32_t>, PoseSample> poses_;
        double simTime_{0.0};
        FluidMaterialInstance water_;

        std::array<FluidInstance *, ::york::fluid::MpmSolver::kMaxMaterials> slots_{};
        // Frames a freed slot waits before reuse, so its clear lands first.
        std::array<int, ::york::fluid::MpmSolver::kMaxMaterials> draining_{};
        uint32_t pendingClear_{0};
        float banked_{0.0f};
        float stainTime_{0.0f};
        uint64_t sequence_{0};
        std::deque<Sent> sent_;
        std::vector<::york::fluid::LiquidResult> inbox_;
        std::optional<std::pair<glm::vec3, glm::vec3>> known_;
        float knownSpeed_{0.0f};
        bool partsRemoved_{false};
        int untaken_{0};
        bool slotsWarned_{false};
        std::vector<::york::fluid::Collider> lastColliders_;
        std::optional<::york::fluid::Report> lastReport_;
        std::optional<::york::fluid::SurfaceReport> lastSurface_;

        Focus focus_;
        WaterRegions waterRegions_;
        WaterSink waterSink_;
        // Per slot: the layer holds its liquid or residue (newest report).
        std::array<bool, ::york::fluid::MpmSolver::kMaxMaterials> layerHolds_{};
        // The layer holds liquid, is still drying, or was handed some since
        // its newest report: it must keep being stepped.
        bool surfaceBusy_{false};
        std::vector<::york::fluid::SurfaceDeposit> drains_;
        std::vector<::york::fluid::Ground> ground_;
        uint64_t groundHash_{0};
        uint64_t groundVersion_{0};
        const TerrainInstance *terrainSource_{};
        uint64_t terrainVersion_{0};
        std::shared_ptr<const std::vector<float>> terrainHeights_;

        StepNow stepNow_;
        // Standalone.
        std::unique_ptr<render::Device> device_;
        std::unique_ptr<compute::Context> context_;
        std::unique_ptr<::york::fluid::LiquidWorld> liquid_;
        bool gpuFailed_{false};

        // The wall runs' decals per drawn Fluid, until the next build.
        std::vector<std::vector<render::FluidStain>> stainStore_;
        std::vector<std::vector<render::FluidSegment>> threadStore_;
        std::vector<std::vector<render::FluidSegment>> trailStore_;
        std::vector<std::vector<render::FluidSheetVertex>> sheetStore_;
        // Frames a slot is kept after liquid was put on the surface for it by
        // hand: until the layer has reported it.
        std::array<int, ::york::fluid::MpmSolver::kMaxMaterials> justDrained_{};
    };
}

#endif // YORK_ENGINE_FLUID_SYSTEM_HXX
