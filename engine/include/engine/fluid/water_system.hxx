#ifndef YORK_ENGINE_FLUID_WATER_SYSTEM_HXX
#define YORK_ENGINE_FLUID_WATER_SYSTEM_HXX

#include <functional>
#include <map>
#include <optional>
#include <vector>

#include <glm/glm.hpp>

#include "engine/core/event.hxx"
#include "engine/core/world/world.hxx"
#include "engine/fluid/water_body.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/fluid/fluid_instance.hxx"
#include "render/resource_id.hxx"

namespace york::engine {
    class TerrainInstance;

    // What the water does to the bodies in it (YorkFluid, P10): on every
    // physics tick, before the solve, each dynamic body overlapping a
    // WaterBody gets
    //   buoyancy  rho g V at the centre of the submerged volume, found by
    //             sampling each collider's shape against the wave surface
    //             (the exact waves of WaterBodyInstance, the CPU mirror),
    //   drag      against the water's own velocity (current plus the waves'
    //             orbital motion), A taken as V^(2/3): 0.5 rho A |v| v plus a
    //             linear rho A sqrt(g L) v for the waves a moving body makes,
    //   spin drag the same for rotation, so a floating thing settles.
    // Forces are capped so a tick's drag never reverses a body's motion (a
    // light body in a fast current would otherwise oscillate). It runs on
    // the CPU with no GPU, so a server and a client agree.
    //
    // A convex-hull collider is treated as its bounding box (its true
    // volume is not known here); boxes, balls and capsules are exact.
    class WaterSystem {
    public:
        WaterSystem(World &world, physics::Simulation &simulation);
        ~WaterSystem();
        WaterSystem(const WaterSystem &) = delete;
        WaterSystem &operator=(const WaterSystem &) = delete;

        [[nodiscard]] const std::vector<WaterBodyInstance *> &bodies() const noexcept { return waters_; }

        // Drawing: the shared grid mesh every body's surface is laid on, the
        // material it wears, and where the viewer is (the grid is finest
        // there). update() re-lays each body's surface once per frame.
        void setSurface(render::MeshId mesh, std::optional<render::MaterialId> material);
        void setFocus(std::function<std::optional<glm::vec3>()> focus) { focus_ = std::move(focus); }
        void update();

        // Open water for the particle solver: each body's footprint and
        // surface plane (the first four), and the liquid it hands back (the
        // body under `position` takes `units` of 1e-15 m^3).
        [[nodiscard]] std::vector<WaterBodyInstance::Plane> regions() const;
        void absorb(glm::vec3 position, std::uint64_t units);

        // One floating body as of the newest tick (tests, debugging).
        struct Floating {
            physics::BodyHandle body{};
            const WaterBodyInstance *water{};
            float submergedVolume{0.0f};   // m^3
            float submergedFraction{0.0f}; // 0..1 of the body's collider volume
            glm::vec3 centre{0.0f};        // of the submerged volume (world)
            glm::vec3 buoyancy{0.0f};      // N
            glm::vec3 drag{0.0f};          // N
        };
        [[nodiscard]] const std::vector<Floating> &floating() const noexcept { return floating_; }
        // Water thrown up as spray by bodies entering it so far (m^3): taken
        // from the bodies' own volume, and emitted as that spray.
        [[nodiscard]] double splashed() const noexcept { return splashed_; }

    private:
        void track(Instance &instance);
        void untrack(Instance &instance);
        void tick(float seconds);
        void apply(WaterBodyInstance &water, float seconds);

        World &world_;
        physics::Simulation &simulation_;
        std::vector<WaterBodyInstance *> waters_;
        std::vector<TerrainInstance *> terrains_;
        std::vector<Floating> floating_;
        // Each floating body's submerged volume a tick ago (m^3), to see it enter.
        std::map<physics::BodyHandle, float> submergedPrev_, submergedNow_;
        Event<Instance *>::Connection splashGone_;
        double splashed_{0.0};
        FluidInstance *splashFluid_{};
        void splash(WaterBodyInstance &water, const physics::RigidBody &body, float entered, glm::vec3 centre, float bodyVolume);
        render::MeshId mesh_{};
        std::optional<render::MaterialId> material_;
        std::function<std::optional<glm::vec3>()> focus_;
        Event<Instance *, Instance *>::Connection added_;
        Event<Instance *, Instance *>::Connection removing_;
        Event<float>::Connection ticked_;
    };
}

#endif // YORK_ENGINE_FLUID_WATER_SYSTEM_HXX
