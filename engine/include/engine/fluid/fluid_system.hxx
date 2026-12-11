#ifndef YORK_ENGINE_FLUID_SYSTEM_HXX
#define YORK_ENGINE_FLUID_SYSTEM_HXX

#include <memory>
#include <optional>
#include <vector>

#include <glm/glm.hpp>

#include "engine/core/event.hxx"
#include "engine/core/world/world.hxx"
#include "engine/physics/simulation.hxx"
#include "render/render_frame.hxx"

namespace york::engine::physics::detail {
    class Workers;
}

namespace york::engine {
    class FluidInstance;
    class TerrainInstance;

    // Steps every Fluid in a World and draws it. Stepping rides the physics:
    // after each fixed tick (PostSimulation) the time is banked and every
    // Fluid advances at kStepRate, against the bodies near it (one
    // Simulation::probeRegion per Fluid per step, so a particle tests a
    // short list, not the world) and any Terrain. So it runs wherever the
    // physics does, the Engine's loop or a headless test. Liquid reaching
    // something fixed becomes a stain on it (each Fluid's StainField).
    // Drawing is the fluid renderer's: each Fluid's particles as one
    // surface and its stains as films on what they lie on.
    class FluidSystem {
    public:
        static constexpr float kStepRate = 120.0f; // fluid steps per simulated second

        // `threads` (1-64) share each step's particle loops; 0 picks up to 4
        // from the machine. Results are the same for any count.
        FluidSystem(World &world, physics::Simulation &simulation, unsigned threads = 0);
        ~FluidSystem();
        FluidSystem(const FluidSystem &) = delete;
        FluidSystem &operator=(const FluidSystem &) = delete;

        // Advances every enabled Fluid by `seconds` now (PostSimulation calls
        // this with the banked time; tests may call it directly).
        void step(float seconds);
        // The mesh a drop is drawn with (the built-in ball, radius 0.5).
        void setDropMesh(render::MeshId mesh) { dropMesh_ = mesh; }
        // Appends, per visible Fluid, its surface for the fluid renderer
        // (`draws`) and a shadow-only batch of its drops (`batches`: the
        // surface itself is drawn by the fluid renderer). Both borrow lists
        // kept here until the next build.
        void build(std::vector<render::InstanceBatch> &batches, std::vector<render::FluidDraw> &draws);
        [[nodiscard]] const std::vector<FluidInstance *> &fluids() const noexcept { return fluids_; }

    private:
        void track(Instance &instance);
        void untrack(Instance &instance);
        void stepFluid(FluidInstance &fluid, float seconds);

        World &world_;
        physics::Simulation &simulation_;
        Event<Instance *, Instance *>::Connection added_;
        Event<Instance *, Instance *>::Connection removing_;
        Event<float>::Connection ticked_;
        std::vector<FluidInstance *> fluids_;
        std::vector<TerrainInstance *> terrains_;
        std::unique_ptr<physics::detail::Workers> workers_;
        float banked_{0.0f};
        bool partsRemoved_{false};
        std::optional<render::MeshId> dropMesh_;
        // One transform list per drawn Fluid; the outer list is sized before
        // any is filled, so the batches' spans stay valid.
        std::vector<std::vector<glm::mat4>> transforms_;
        std::vector<std::vector<render::FluidParticle>> particles_;
        std::vector<std::vector<render::FluidStain>> stains_;
    };
}

#endif // YORK_ENGINE_FLUID_SYSTEM_HXX
