#ifndef YORK_FLUID_SURFACE_LAYER_HXX
#define YORK_FLUID_SURFACE_LAYER_HXX

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include "compute/context.hxx"
#include "compute/readback.hxx"
#include "fluid/mpm_solver.hxx"

// YorkFluid's surface liquid layer: liquid lying on the ground and on fixed
// geometry as a film or a pool, thinner than the MPM solver's particles can
// show (a 7.5 mm particle on a floor is a bead, not a film; a film of them
// clumps into filaments and rings). The solver hands it every settled
// sub-particle film (Impact::kFilm) and spray deposit on the surfaces it
// takes (Collider::absorbs with Collider::toLayer, facing up), on the GPU in
// the same command buffer; the caller may add deposits of its own.
//
// Storage: a clipmap of three square levels of height-field cells (2, 8 and
// 32 cm by default) centred on a focus (the camera). A place belongs to the
// finest level whose square holds it; the coarser levels keep no liquid
// under a finer one (their "hole"). Every square is aligned to the coarsest
// cell, so a cell of one level is wholly inside or outside another's square.
// When the focus moves far enough the levels are re-centred and the liquid
// is moved between them (summed into a coarser cell, or spread evenly over
// a finer one's cells), so it is never lost on the way.
//
// Volume is counted in whole kVolumeUnit (1e-12 m^3) in uint32 per cell:
// every transfer is subtracted from one cell and added to another as an
// integer, so the layer conserves volume exactly (summed in 64 bits).
//
// Flow, per substep (at most Settings::maxSubstep):
//   flux    virtual pipes (O'Brien & Hodgins 1995, Mei et al. 2007) between
//           each cell and its 4 neighbours, driven by the difference in
//           surface height (bed + depth). The pipe's cross-section is the
//           upwind depth times the cell's width, and thin-film (lubrication)
//           viscosity damps it by 3 nu / h^2, so a film of blood creeps and
//           honey stays where it landed while water runs. Pinning: liquid
//           only advances onto a dry cell from a cell deeper than its
//           material's pool depth (less on a slope), so a pool stands a few
//           millimetres deep and stops spreading; a cell drains no lower
//           than its material's film depth (a wet trail). Different liquids
//           do not flow into each other: their pools lie side by side.
//           Over a ledge (a drop past spillDrop) the outflow is a spill:
//           it leaves the layer as SurfaceSpill records for the caller to
//           pour back into the solver as particles (LiquidWorld does).
//   update  integer volumes moved, then evaporation (Material::evaporation,
//           metres of depth a second, stochastically rounded so the mean
//           rate is exact), soaking into a porous bed (Ground::porosity),
//           and the residue both leave behind (Material::solids).
// The bed (the height of the surface under each cell) is found where it is
// needed (a deposit, the cell next to a wet one): the highest upward-facing
// surface of the ground shapes or the terrain at or below the liquid's
// level there, so a table's top and the floor under it are told apart.
//
// Each frame record() runs: [remap], deposit, bed, (flux, update) per
// substep, collect, the per-cell kernels only over each level's rectangle
// round where liquid is, arrives or may settle (SurfaceStep::hint), so a
// small pool costs little; residue totals and the stain map are updated
// there only (nothing changes elsewhere); the report (volumes per material, what evaporated, soaked
// in or spilled, the wet bounds) comes back through a Readback 1-2 frames
// later (retire(), takeReport()). cells() is what the renderer reads.
namespace york::fluid {
    struct SurfaceLevel {
        float cellSize{0.02f}; // m
        uint32_t size{256};    // cells along each side
    };

    // How a liquid behaves as a film or pool.
    struct SurfaceMaterial {
        float poolDepth{0.003f};   // m: a pool's depth on a flat surface (its edge advances past it)
        float filmDepth{0.0002f};  // m: a film a wet surface keeps as the liquid drains away
        float viscosity{1.0e-6f};  // m^2/s, kinematic (dynamic viscosity / density)
        float evaporation{0.0f};   // m/s of depth lost from a wet surface
        float solids{0.0f};        // 0..1 of what evaporates or soaks in that stays as residue
        // Linear colours the grass stain map uses: of the wet liquid, and of
        // its residue; staining 0 leaves grass alone (water).
        glm::vec3 stainColor{0.2f, 0.01f, 0.01f};
        glm::vec3 driedColor{0.05f, 0.01f, 0.01f};
        float staining{0.0f};
    };

    // A fixed solid whose top liquid lies on.
    struct Ground {
        ColliderShape shape{ColliderShape::Box};
        glm::vec3 position{0.0f};
        glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
        glm::vec3 extents{0.5f}; // as Collider::extents
        float porosity{0.0f};    // 0..1: how fast liquid soaks into it (1: kSoakRate)
    };

    // A height-field terrain centred on the origin (render's TerrainInstance
    // layout): `resolution`^2 heights, z rows of x columns, `size` metres
    // across. `version` changes whenever the heights do.
    struct GroundTerrain {
        std::shared_ptr<const std::vector<float>> heights;
        int resolution{0};
        float size{0.0f};
        uint64_t version{0};
        float porosity{0.6f};
    };

    // Liquid put straight onto the surface at `position` (on it).
    struct SurfaceDeposit {
        glm::vec3 position{0.0f};
        float volume{0.0f}; // m^3
        uint32_t material{0};
    };

    // Liquid that ran over a ledge: whole volume units, from where and how fast.
    struct SurfaceSpill {
        glm::vec3 position{0.0f};
        uint32_t units{0};
        glm::vec3 velocity{0.0f};
        uint32_t material{0};
    };

    struct SurfaceReport {
        uint64_t frame{0};
        // m^3 per material: held in the cells (and in spills not yet
        // handed back), and what left this frame by evaporation and by
        // soaking in. Residue: m^3 of dried solids.
        std::array<double, 15> volume{};
        std::array<double, 15> evaporated{};
        std::array<double, 15> soaked{};
        std::array<double, 15> residue{};
        std::vector<SurfaceSpill> spills;
        uint32_t wetCells{0};
        uint32_t dampCells{0}; // cells with no liquid left, still drying
        double lost{0.0}; // m^3 deposited outside every level (dropped)
        bool hasBounds{false};
        glm::vec3 boundsMin{0.0f};
        glm::vec3 boundsMax{0.0f};
        float maxDepth{0.0f};
    };

    // One frame's inputs.
    struct SurfaceStep {
        float dt{1.0f / 60.0f};
        float gravity{9.81f};
        glm::vec3 focus{0.0f};
        std::span<const SurfaceMaterial> materials{};
        std::span<const Ground> ground{};
        // A different value tells the layer the ground changed: every known
        // bed is found again.
        uint64_t groundVersion{0};
        const GroundTerrain *terrain{nullptr};
        std::span<const SurfaceDeposit> deposits{};
        uint32_t clearMask{0}; // materials whose liquid and residue go (bit per id)
        // The solver's impacts this frame, read on the GPU (MpmSolver::
        // impactSource()); colliders whose bit is set in layerColliders
        // hand their films and spray deposits to the layer.
        const MpmSolver *solver{nullptr};
        std::array<uint32_t, 4> layerColliders{};
        // A box liquid may settle in this frame (the solver's liquid): the
        // layer is stepped there as well as round its own wet cells and the
        // deposits.
        std::optional<std::pair<glm::vec3, glm::vec3>> hint{};
    };

    class SurfaceLayer {
    public:
        static constexpr uint32_t kLevels = 3;
        static constexpr double kVolumeUnit = 1.0e-12; // m^3
        // m/s a fully porous bed soaks liquid in.
        static constexpr float kSoakRate = 5.0e-6f;
        // Surfaces facing up at least this much (normal.y) take liquid; the
        // rest are walls (the caller's).
        static constexpr float kFloorNormal = 0.7f;

        struct Settings {
            std::array<SurfaceLevel, kLevels> levels{{{0.02f, 512}, {0.08f, 256}, {0.32f, 256}}};
            uint32_t maxGround{256};
            uint32_t maxDeposits{4096};
            uint32_t maxSpills{1024};
            float maxSubstep{1.0f / 60.0f};
            uint32_t maxSubsteps{4};
            // m the focus may move from the finest level's centre before
            // the levels are re-centred.
            float recentre{1.0f};
        };

        // A level's placement as the cells were last recorded.
        struct Placement {
            glm::vec2 origin{0.0f}; // world x, z of cell (0, 0)'s corner
            float cellSize{0.02f};
            uint32_t size{0};
            uint32_t first{0};      // index of its cell (0, 0) in cells()
        };

        SurfaceLayer(compute::Context &context, Settings settings);
        explicit SurfaceLayer(compute::Context &context) : SurfaceLayer{context, Settings{}} {}
        ~SurfaceLayer();
        SurfaceLayer(const SurfaceLayer &) = delete;
        SurfaceLayer &operator=(const SurfaceLayer &) = delete;

        [[nodiscard]] static std::vector<compute::KernelSpec> kernels();
        // The bed the layer finds under `point` (on the CPU, as the bed
        // kernel does): the highest top of the ground or terrain at or below
        // it along the vertical, if any.
        [[nodiscard]] static std::optional<float> bedBelow(std::span<const Ground> ground, const GroundTerrain *terrain,
                                                           glm::vec3 point);

        // Records a frame (after the solver's record() in the same command
        // buffer, when step.solver is set). Returns the layer's frame number.
        // Ends with a barrier making cells() visible to vertex and fragment
        // shaders later on the queue; starts with one after their reads.
        uint64_t record(vk::CommandBuffer commands, const SurfaceStep &step);
        void retire(uint64_t frame);
        // record() + submitAndWait + retire(): tests and tools.
        void step(const SurfaceStep &step);
        [[nodiscard]] std::optional<SurfaceReport> takeReport();
        // The newest report, taken or not (what the renderer draws by).
        [[nodiscard]] const std::optional<SurfaceReport> &latest() const noexcept { return latest_; }
        // Whether the layer may hold liquid or residue (as of the newest
        // report, plus deposits since): stepping it does something.
        [[nodiscard]] bool active() const noexcept { return active_; }
        // Volumes that left since construction (m^3 per material), summed
        // over every retired report.
        [[nodiscard]] const std::array<double, 15> &evaporatedTotal() const noexcept { return evaporatedTotal_; }
        [[nodiscard]] const std::array<double, 15> &soakedTotal() const noexcept { return soakedTotal_; }

        // Cell state (uvec4 per cell, all levels in turn, see Placement):
        // x volume units, y bed height (float bits, once known), z residue
        // units, w meta (shaders/surface/common.glsl).
        [[nodiscard]] const compute::Buffer &cells() const noexcept { return cells_; }
        // A grass stain per cell of level 1 (packed RGBA8: linear colour,
        // amount), level 0's folded in: what the grass programs sample.
        [[nodiscard]] const compute::Buffer &stainMap() const noexcept { return stain_; }
        [[nodiscard]] const std::array<Placement, kLevels> &placements() const noexcept { return placements_; }
        [[nodiscard]] const Settings &settings() const noexcept { return settings_; }
        [[nodiscard]] uint32_t totalCells() const noexcept { return totalCells_; }
        [[nodiscard]] std::vector<std::pair<std::string, double>> timings();

        // The cells read back now (waits for the GPU; tests).
        struct CellState {
            double depth{0.0};   // m
            float bed{0.0f};     // m (NaN when not known)
            double residue{0.0}; // m
            uint32_t material{15};
        };
        [[nodiscard]] std::vector<CellState> download(uint32_t level);

    private:
        void place(glm::vec3 focus, std::array<Placement, kLevels> &out) const;
        void writeParams(uint32_t slot, const SurfaceStep &step, float dt, uint32_t deposits, uint32_t flags);

        compute::Context &context_;
        Settings settings_;
        uint32_t totalCells_{0};
        std::array<Placement, kLevels> placements_{};
        bool placed_{false};
        compute::Buffer cells_, flux_, spill_, scratch_, stain_, report_;
        compute::Buffer terrain_;
        std::deque<compute::Buffer> terrainStaging_;
        uint64_t terrainVersion_{0};
        int terrainResolution_{0};
        float terrainSize_{0.0f};
        float terrainPorosity_{0.0f};
        uint64_t groundVersion_{0};
        // The wet cells' bounds (world x, z) in the newest report.
        std::optional<std::pair<glm::vec2, glm::vec2>> wetBounds_;
        std::vector<compute::Buffer> params_;
        std::vector<compute::Buffer> deposits_;
        compute::Readback readback_;
        compute::Profiler profiler_;
        uint64_t frame_{0};
        uint64_t retired_{0};
        uint32_t seed_{0x9E3779B9u};
        bool active_{false};
        // Deposits recorded since the newest retired report (it does not
        // know of them yet): the layer is active until it does.
        std::deque<std::pair<uint64_t, bool>> deposited_;
        std::optional<SurfaceReport> latest_;
        bool latestTaken_{true};
        std::array<double, 15> evaporatedTotal_{};
        std::array<double, 15> soakedTotal_{};
    };
}

#endif // YORK_FLUID_SURFACE_LAYER_HXX
