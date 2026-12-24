#ifndef YORK_ENGINE_FLUID_WATER_BODY_HXX
#define YORK_ENGINE_FLUID_WATER_BODY_HXX

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>
#include <string>

#include <glm/glm.hpp>

#include "engine/core/event.hxx"
#include "engine/core/instance.hxx"
#include "engine/fluid/fluid_material.hxx"
#include "engine/fluid/water_field.hxx"
#include "engine/fluid/water_waves.hxx"
#include "engine/render/renderable_instance.hxx"
#include "types/mesh_data.hxx"
#include "types/vertex.hxx"

namespace york::engine {
    // A region of liquid in the World (YorkFluid, P10): a pond, a river, the
    // sea. It is the one place the engine says where deep water is, with a
    // level, a bed, a current and the waves on it; everything that wants to
    // know (buoyancy, swimming, the height field and the particles, which
    // exchange volume with it) asks it.
    //
    // A beach: with UseTerrain the bed is the World's Terrain under the
    // water (the body is then a sea or a lake over real ground: the water
    // stands where the ground is below its level, and the waves shoal and
    // flatten toward the shore). A river with Flow and UseTerrain is fed at
    // its upstream side and runs downhill over the Terrain.
    //
    // The region is the axis-aligned box centred at Position with the given
    // Size: its top face is the water's rest level, its bottom the bed (the
    // depth, which sets how waves travel). Waves come from the wind (a
    // JONSWAP sea: WindSpeed, WindDirection, Fetch) and ride on the level;
    // Current is how fast the water itself moves (a river's flow). The
    // liquid is its Material's (density; plain water if none).
    class TerrainInstance;

    class WaterBodyInstance final : public Instance, public RenderableInstance {
    public:
        explicit WaterBodyInstance(std::string name = "WaterBody");
        ~WaterBodyInstance() override;

        // ---- Properties ------------------------------------------------------
        [[nodiscard]] glm::vec3 position() const noexcept { return position_; }
        void setPosition(glm::vec3 position);
        // Metres: x and z across, y the depth.
        [[nodiscard]] glm::vec3 size() const noexcept { return size_; }
        void setSize(glm::vec3 size);
        [[nodiscard]] FluidMaterialInstance *material() const noexcept { return material_; }
        void setMaterial(FluidMaterialInstance *material);
        [[nodiscard]] const FluidMaterialInstance *effectiveMaterial() const;
        // kg/m^3 of the liquid.
        [[nodiscard]] float density() const;
        // m/s at 10 m height; 0 is flat water.
        [[nodiscard]] float windSpeed() const noexcept { return waves_.windSpeed; }
        void setWindSpeed(float metresPerSecond);
        // Degrees, from +X toward +Z: where the wind blows to.
        [[nodiscard]] float windDirection() const noexcept;
        void setWindDirection(float degrees);
        // Metres of open water the wind has crossed (waves grow with it).
        [[nodiscard]] float fetch() const noexcept { return waves_.fetch; }
        void setFetch(float metres);
        // Multiplier on every wave's height.
        [[nodiscard]] float waveScale() const noexcept { return waves_.amplitudeScale; }
        void setWaveScale(float scale);
        [[nodiscard]] int seed() const noexcept { return static_cast<int>(waves_.seed); }
        void setSeed(int seed);
        // m/s: the water's own flow (a river's current).
        [[nodiscard]] glm::vec3 current() const noexcept { return current_; }
        void setCurrent(glm::vec3 current);

        // Flow: the water is simulated as a height field (WaterField) that
        // flows, instead of a still level. A pond finds its level and carries
        // waves at sqrt(g d); a river is fed FlowRate m^3/s at its upstream
        // side (the side Current points away from), runs down a bed that
        // falls BedSlope metres a metre, and leaves by the open far side.
        [[nodiscard]] bool flow() const noexcept { return flow_; }
        void setFlow(bool enabled);
        [[nodiscard]] float cellSize() const noexcept { return cellSize_; }
        void setCellSize(float metres);
        [[nodiscard]] float flowRate() const noexcept { return flowRate_; }
        void setFlowRate(float cubicMetresPerSecond);
        [[nodiscard]] float bedSlope() const noexcept { return bedSlope_; }
        void setBedSlope(float metresPerMetre);
        [[nodiscard]] float roughness() const noexcept { return roughness_; }
        void setRoughness(float manning);
        // The bed is the Terrain's (set by the WaterSystem, which finds the
        // World's Terrain); it takes effect at the next field build.
        [[nodiscard]] bool useTerrain() const noexcept { return useTerrain_; }
        void setUseTerrain(bool enabled);
        [[nodiscard]] const TerrainInstance *terrain() const noexcept { return terrain_; }
        void setTerrain(const TerrainInstance *terrain);
        // How deep the water is at (x, z): its surface (level only, no
        // waves) over the bed; zero where the ground is dry.
        [[nodiscard]] float depthAt(float x, float z) const;
        // The height field, once it has run (null without Flow).
        [[nodiscard]] const fluid::WaterField *field() const noexcept { return water_.get(); }
        // The bed under (x, z) and the lowest it gets anywhere.
        [[nodiscard]] float bedHeight(float x, float z) const;
        [[nodiscard]] float lowestBed() const noexcept;

        // ---- Queries (world space, at the body's own clock) ------------------
        // The level the water rests at, and the bed.
        // (Rises as liquid is added by take(); see there.)
        [[nodiscard]] float restLevel() const noexcept { return position_.y + size_.y * 0.5f + rise_; }
        [[nodiscard]] float bedLevel() const noexcept { return position_.y - size_.y * 0.5f; }

        // ---- Volume from particles ---------------------------------------------
        // The solver hands this body the liquid that went under its surface
        // (shaders/mpm/water.glsl), in whole units of 1e-15 m^3, at the world
        // point it did. A body with Flow puts it into the height field's
        // cell there (whole 1e-9 m^3 units, the remainder carried, so the
        // field's ledger is exact); a still one raises its level by that
        // volume over the area its water covers. taken() is the total, m^3.
        // False when the point is not over this body.
        bool take(float x, float z, std::uint64_t units);
        [[nodiscard]] double taken() const noexcept { return static_cast<double>(takenUnits_) * 1.0e-15; }
        // Puts back what the volume `cubicMetres` raised (a splash taking
        // water off the body); returns what it could take.
        double give(float x, float z, double cubicMetres);
        // Puts back volume give() took and nobody used.
        void putBack(float x, float z, double cubicMetres);
        // The plane the particle solver tests against (footprint, level at
        // its centre, slopes); false when there is no water to speak of.
        struct Plane {
            glm::vec2 min{0.0f}, max{0.0f};
            float level{0.0f}, slopeX{0.0f}, slopeZ{0.0f};
        };
        [[nodiscard]] bool plane(Plane &out) const;
        // Whether (x, z) lies over the water.
        [[nodiscard]] bool covers(float x, float z) const noexcept;
        // The water's surface height at (x, z) (rest level plus waves).
        [[nodiscard]] float surfaceHeight(float x, float z) const;
        // Height and the upward normal there.
        [[nodiscard]] fluid::WaveField::Sample surface(float x, float z) const;
        // The velocity of the water at a world point: the current plus the
        // waves' orbital motion (zero above the surface's reach; the body of
        // water below the bed is not water).
        [[nodiscard]] glm::vec3 velocityAt(glm::vec3 point) const;
        // Whether a world point is under the surface and over the bed.
        [[nodiscard]] bool submerged(glm::vec3 point) const;

        // Seconds this water has run (advanced by the WaterSystem on every
        // physics tick, so the waves are the same on a server and a client
        // that count the same ticks).
        [[nodiscard]] double time() const noexcept { return time_; }
        void advance(float seconds);
        // How far the surface texture has been carried by the water's flow
        // (m): the integral of the flow at the body's centre, so a river's
        // texture moves as fast as the river does.
        [[nodiscard]] glm::vec2 drift() const noexcept { return glm::vec2{drift_}; }
        void setTime(const double seconds) noexcept { time_ = seconds; }
        [[nodiscard]] const fluid::WaveField &waves() const;

        // ---- Drawing -----------------------------------------------------------
        // The water is drawn as one grid mesh whose vertices this body
        // rewrites every frame at its true surface (waves and flow), packed
        // densest round the focus (the camera) and sparser toward the far
        // edges of the body, so a sea reaches the horizon with the detail
        // near the viewer. The grid is shared: the Engine uploads
        // surfaceGridMesh() once and hands the id to every body.
        static constexpr int kSurfaceQuads = 160;
        [[nodiscard]] static types::MeshData surfaceGridMesh();
        void setSurfaceMesh(render::MeshId mesh, std::optional<render::MaterialId> material);
        // Re-lays the grid for a viewer at `focus` and fires VisualChanged.
        void updateSurface(glm::vec3 focus);
        [[nodiscard]] std::span<const types::Vertex> surfaceVertices() const noexcept { return surface_; }
        [[nodiscard]] render::RenderItem visualTransform() const override;
        [[nodiscard]] Instance &instance() noexcept override { return *this; }

    private:
        void invalidate() noexcept { field_.reset(); water_.reset(); }
        void buildField();
        // 0 -x, 1 +x, 2 -z, 3 +z: the side the water enters by.
        [[nodiscard]] int upstreamSide() const noexcept;

        glm::vec3 position_{0.0f};
        glm::vec3 size_{200.0f, 20.0f, 200.0f};
        FluidMaterialInstance *material_{};
        Event<Instance *>::Connection materialGone_;
        fluid::WaveSettings waves_{};
        glm::vec3 current_{0.0f};
        double time_{0.0};
        bool flow_{false};
        float cellSize_{1.0f};
        float flowRate_{0.0f};
        float bedSlope_{0.0f};
        float roughness_{0.03f};
        bool useTerrain_{false};
        float rise_{0.0f};           // m, from take() on a body with no field
        float wetArea_{0.0f};        // m^2 of ground under the water (still bodies)
        std::uint64_t takenUnits_{0};
        std::uint64_t carry_{0};     // 1e-15 m^3 not yet a whole field unit
        std::int64_t carryRise_{0};  // the same, for a still body
        [[nodiscard]] float wetArea() const;
        const TerrainInstance *terrain_{};
        float terrainLowest_{0.0f};
        glm::dvec2 drift_{0.0};
        mutable std::unique_ptr<fluid::WaveField> field_;
        std::unique_ptr<fluid::WaterField> water_;
        render::MeshId surfaceMesh_{};
        std::optional<render::MaterialId> surfaceMaterial_;
        std::vector<types::Vertex> surface_;
    };
}

#endif // YORK_ENGINE_FLUID_WATER_BODY_HXX
