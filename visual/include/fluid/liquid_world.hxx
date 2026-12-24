#ifndef YORK_FLUID_LIQUID_WORLD_HXX
#define YORK_FLUID_LIQUID_WORLD_HXX

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <glm/glm.hpp>

#include "fluid/mpm_solver.hxx"
#include "fluid/surface_layer.hxx"

// The liquid of one World on the GPU: an MpmSolver and the SurfaceLayer its
// settled films become (in the same command buffer), driven by what the engine
// asks of it each frame (a LiquidFrame: time to advance, the material table,
// particles to add, liquids to clear, the solids round the liquid), and what
// it did coming back (LiquidResult: the solver's report, tagged with the
// frame that asked for it).
//
// Two ways to run it:
//   with a renderer  apply() each frame's commands as they arrive (frames the
//                    renderer skips add up), record() into the frame's
//                    command buffer before the passes that draw the liquid,
//                    retire() once that frame's fence signals; then the
//                    renderer draws MpmSolver::renderParticles() as it is.
//   on its own       step(): apply, record, submit and wait, retire (a
//                    headless engine, a server, tests).
// Either way takeResults() hands the finished reports back.
//
// The solver's grid needs an origin near the liquid: it is placed under the
// liquid's last reported bounds, grown by how far the liquid can have moved
// since (the report is one to two frames late), and under everything emitted
// since that report (this frame's emits and those of frames still in flight,
// which the report does not know of yet). The grid reaches kReach metres from there: a particle beyond
// it, or below LiquidFrame::killBelow, is removed.
//
// The surface layer is stepped whenever it holds liquid, even with no
// particle left. What runs off a ledge in it (SurfaceSpill) is poured back
// into the solver as particles, gathered per material and few-centimetre
// place until a whole particle's volume is there; what is too little for a
// particle when it stops coming goes back onto the surface below.
namespace york::fluid {
    // One frame of commands for the world's liquid (engine to renderer).
    struct LiquidFrame {
        uint64_t sequence{0};           // the engine's number for the frame; results carry it
        float dt{0.0f};                 // simulated seconds to advance (0: draw only)
        glm::vec3 gravity{0.0f, -9.81f, 0.0f};
        std::vector<Material> materials; // by material id (one per liquid); at most MpmSolver::kMaxMaterials
        std::vector<EmitParticle> emits;
        std::vector<SprayDrop> spray;   // spray drops to add (MpmSolver::emitSpray)
        uint32_t clearMask{0};          // materials whose particles and spray go (bit per id)
        std::vector<Collider> colliders; // at most the solver's maxColliders; Impact::collider indexes them
        float killBelow{-200.0f};       // particles under this height are removed (m)
        uint32_t absorbMask{0};         // materials whose settled film is absorbed (StepParams::absorbMask)
        uint32_t sprayMask{0};          // materials whose detached bulk breaks up into spray (StepParams::sprayMask)
        // Open water that takes liquid (StepParams::waters): the bodies'
        // footprints and surfaces, and the materials that sink into them.
        std::vector<StepParams::Water> waters;
        uint32_t waterMask{0};
        // The surface layer: its materials (by material id; none: no layer
        // this frame), the camera it is centred on, the fixed ground and
        // terrain liquid lies on, and liquid put straight onto it. clearMask
        // clears its liquid and residue too.
        struct Surface {
            glm::vec3 focus{0.0f};
            std::vector<SurfaceMaterial> materials;
            std::vector<Ground> ground;
            uint64_t groundVersion{0}; // changes when the ground does
            std::optional<GroundTerrain> terrain;
            std::vector<SurfaceDeposit> deposits;
        } surface;

        [[nodiscard]] bool empty() const noexcept {
            return dt <= 0.0f && emits.empty() && spray.empty() && clearMask == 0 && materials.empty() &&
                   surface.deposits.empty();
        }
    };

    struct LiquidResult {
        uint64_t sequence{0}; // the LiquidFrame the report answers (the last applied before its record)
        // The solver's report; false: the solver did not step that frame
        // (only the surface layer did) and `report` is empty.
        bool solved{true};
        Report report;
        std::optional<SurfaceReport> surface;
    };

    class LiquidWorld {
    public:
        // Most simulated time one record() advances: a slow frame runs the
        // liquid in slow motion rather than with ever more substeps.
        static constexpr float kMaxStep = 1.0f / 20.0f;
        // Metres of grid past its origin (the solver's 4096 cells, less a margin).
        static constexpr float kReach = 59.0f;

        LiquidWorld(compute::Context &context, MpmSolver::Settings settings);
        explicit LiquidWorld(compute::Context &context) : LiquidWorld{context, MpmSolver::Settings{}} {}

        // Queues a frame's commands for the next record(). Emits and clears
        // add up, time adds up (to kMaxStep), the newest materials, colliders,
        // gravity and absorb mask win.
        void apply(const LiquidFrame &frame);
        // record() would do something.
        [[nodiscard]] bool due() const noexcept;
        // Records the queued step into `commands` (the Context's frame begun).
        // Returns the solver frame, 0 when nothing was due.
        uint64_t record(vk::CommandBuffer commands);
        // Every recorded frame up to `frame` has finished on the GPU.
        void retire(uint64_t frame);
        // apply(), then record(), submitAndWait and retire(): synchronously.
        void step(const LiquidFrame &frame);
        // Every report finished since the last take, oldest first.
        [[nodiscard]] std::vector<LiquidResult> takeResults();

        [[nodiscard]] MpmSolver &solver() noexcept { return solver_; }
        [[nodiscard]] const MpmSolver &solver() const noexcept { return solver_; }
        // Whether the solver may hold particles or spray (an upper bound is not 0).
        [[nodiscard]] bool hasParticles() const noexcept {
            return solver_.particleBound() > 0 || solver_.sprayBound() > 0;
        }
        // A box the liquid surely lies in for what was last recorded: the
        // newest reported bounds grown by the motion since, and the emits.
        [[nodiscard]] std::optional<std::pair<glm::vec3, glm::vec3>> bounds() const noexcept { return drawn_; }
        // GPU milliseconds per solver and surface phase of the newest finished frame.
        [[nodiscard]] std::vector<std::pair<std::string, double>> timings();

        [[nodiscard]] SurfaceLayer &surface() noexcept { return *surface_; }
        [[nodiscard]] const SurfaceLayer &surface() const noexcept { return *surface_; }
        // Whether the surface layer holds liquid (or was handed some).
        [[nodiscard]] bool surfaceActive() const noexcept { return surface_->active() || !deposits_.empty(); }
        // Spilled liquid gathered toward a particle and not emitted yet (m^3).
        [[nodiscard]] double spillReservoir() const noexcept;
        // The materials the layer was last stepped with (the renderer's table).
        [[nodiscard]] const std::vector<SurfaceMaterial> &surfaceMaterials() const noexcept { return surfaceMaterials_; }

    private:
        // Spills poured back into the solver (gathered per material and place).
        void gatherSpills(const SurfaceReport &report);
        [[nodiscard]] uint64_t recordSolver(vk::CommandBuffer commands);
        void emitSpills(float dt);

        compute::Context &context_;
        MpmSolver solver_;
        std::unique_ptr<SurfaceLayer> surface_;
        std::vector<SurfaceMaterial> surfaceMaterials_;
        std::vector<Ground> ground_;
        uint64_t groundVersion_{0};
        std::optional<GroundTerrain> terrain_;
        glm::vec3 focus_{0.0f};
        std::vector<SurfaceDeposit> deposits_;
        uint32_t surfaceClear_{0};
        struct Gathered {
            double volume{0.0};
            glm::vec3 position{0.0f}; // volume-weighted sums
            glm::vec3 velocity{0.0f};
            float idle{0.0f};         // s since it last grew
        };
        std::map<std::tuple<uint32_t, int, int, int>, Gathered> spills_;
        // One record() of each: the frames it recorded (0: not stepped).
        struct Pair {
            uint64_t frame{0};
            uint64_t solver{0};
            uint64_t surface{0};
            uint64_t sequence{0};
        };
        std::deque<Pair> pairs_;
        uint64_t frame_{0};
        float dt_{0.0f};
        glm::vec3 gravity_{0.0f, -9.81f, 0.0f};
        std::vector<Collider> colliders_;
        float killBelow_{-200.0f};
        uint32_t absorbMask_{0};
        uint32_t sprayMask_{0};
        std::vector<StepParams::Water> waters_;
        uint32_t waterMask_{0};
        uint64_t sequence_{0};
        bool emitted_{false};
        glm::vec3 emitMin_{0.0f}, emitMax_{0.0f};
        // The newest report's bounds and speed, and the time recorded since it.
        std::optional<std::pair<glm::vec3, glm::vec3>> known_;
        float knownSpeed_{0.0f};
        uint64_t knownFrame_{0};
        std::optional<std::pair<glm::vec3, glm::vec3>> drawn_;
        // What each frame recorded since the newest report did: its emits'
        // box (one step's travel either way) and their fastest speed.
        struct Recorded {
            uint64_t frame{0};
            uint64_t sequence{0};
            float dt{0.0f};
            bool emitted{false};
            glm::vec3 emitMin{0.0f}, emitMax{0.0f};
            float emitSpeed{0.0f};
        };
        std::deque<Recorded> recorded_;
        float emitSpeed_{0.0f};
        std::vector<LiquidResult> results_;
    };
}

#endif // YORK_FLUID_LIQUID_WORLD_HXX
