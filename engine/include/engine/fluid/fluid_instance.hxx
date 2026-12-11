#ifndef YORK_ENGINE_FLUID_INSTANCE_HXX
#define YORK_ENGINE_FLUID_INSTANCE_HXX

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <glm/glm.hpp>

#include <optional>

#include "engine/core/instance.hxx"
#include "engine/fluid/fluid_solver.hxx"
#include "engine/fluid/fluid_stains.hxx"
#include "render/resource_id.hxx"

namespace york::engine {
    // A body of particle liquid in the World (YorkFluid tier 1): blood, a
    // splash, a spill. Anywhere in the World; the FluidSystem steps every one
    // against the physics bodies and terrain and draws its particles. Scripts
    // pour liquid in with Emit/EmitBox and read where it landed with
    // TakeImpacts. One Fluid is one liquid (its material); use several for
    // several liquids.
    class FluidInstance final : public Instance {
    public:
        explicit FluidInstance(std::string name = "Fluid");

        // Material ---------------------------------------------------------
        [[nodiscard]] const glm::vec3 &color() const noexcept { return material_.color; }
        void setColor(glm::vec3 color);
        // 0..1: thickness (XSPH blend). Blood ~0.3, water ~0.05.
        [[nodiscard]] float viscosity() const noexcept { return material_.viscosity; }
        void setViscosity(float value);
        // Per second: how fast motion dies away (air drag, a pool settling).
        [[nodiscard]] float drag() const noexcept { return material_.drag; }
        void setDrag(float value);
        // 0..1: surface tension, beading drops and holding a stream together.
        [[nodiscard]] float cohesion() const noexcept { return material_.cohesion; }
        void setCohesion(float value);
        // 0..1: bounce off solids.
        [[nodiscard]] float restitution() const noexcept { return material_.restitution; }
        void setRestitution(float value);
        // 0..1: how much slide a surface takes out each step (1 = sticks where it lands).
        [[nodiscard]] float friction() const noexcept { return material_.friction; }
        void setFriction(float value);
        // 0..1: how much it clings to what it touches (blood on a face).
        [[nodiscard]] float adhesion() const noexcept { return material_.adhesion; }
        void setAdhesion(float value);

        // Simulation ---------------------------------------------------------
        // Metres: one particle's radius, which sets the whole scale (the
        // smoothing kernel is 2.6 of them).
        [[nodiscard]] float particleRadius() const noexcept { return settings_.particleRadius; }
        void setParticleRadius(float metres);
        [[nodiscard]] int maxParticles() const noexcept { return static_cast<int>(settings_.maxParticles); }
        void setMaxParticles(int count);
        // Seconds a particle lives (0 = until it falls out of the world).
        [[nodiscard]] float lifetime() const noexcept { return settings_.lifetime; }
        void setLifetime(float seconds);
        // m/s into a surface at first touch reported by TakeImpacts.
        [[nodiscard]] float impactSpeed() const noexcept { return settings_.impactSpeed; }
        void setImpactSpeed(float speed);
        [[nodiscard]] bool enabled() const noexcept { return enabled_; }
        void setEnabled(bool enabled) { enabled_ = enabled; }
        // A drop that lands is reported (TakeImpacts) and removed: rain.
        [[nodiscard]] bool killOnImpact() const noexcept { return settings_.killOnImpact; }
        void setKillOnImpact(bool value);
        // Density relaxations per step (0-8). Sparse spray needs one; 0 with
        // no Viscosity or Cohesion is free-flying drops (rain), far cheaper.
        [[nodiscard]] int solverIterations() const noexcept { return static_cast<int>(settings_.solverIterations); }
        void setSolverIterations(int iterations);

        // Stains ------------------------------------------------------------
        // Liquid that lands on something fixed (a static part, the terrain)
        // leaves the simulation and lies there as a stain: a film that
        // spreads to the area its volume covers at StainThickness, runs down
        // walls, and dries over DryTime to Residue of itself in DriedColor
        // (blood a dark crust, water nothing). Each stain's outline is its
        // own. Off: drops pile up as particles, as before.
        [[nodiscard]] bool stainsEnabled() const noexcept { return settings_.depositOnContact; }
        void setStainsEnabled(bool value);
        [[nodiscard]] float stainThickness() const noexcept { return stains_.settings().filmThickness; }
        void setStainThickness(float metres);
        [[nodiscard]] float spreadTime() const noexcept { return stains_.settings().spreadTime; }
        void setSpreadTime(float seconds);
        [[nodiscard]] float dryTime() const noexcept { return stains_.settings().dryTime; }
        void setDryTime(float seconds);
        [[nodiscard]] float residue() const noexcept { return stains_.settings().residue; }
        void setResidue(float value);
        [[nodiscard]] int maxStains() const noexcept { return static_cast<int>(stains_.settings().maxStains); }
        void setMaxStains(int count);
        // m/s a full run creeps down a wall.
        [[nodiscard]] float runSpeed() const noexcept { return stains_.settings().runSpeed; }
        void setRunSpeed(float speed);
        [[nodiscard]] const glm::vec3 &driedColor() const noexcept { return driedColor_; }
        void setDriedColor(glm::vec3 color);
        // 0..1: how much the surface under it darkens, soaked (water on stone).
        [[nodiscard]] float wetting() const noexcept { return wetting_; }
        void setWetting(float value);
        // 0..1: a thin-film rainbow in its reflection (oil).
        [[nodiscard]] float iridescence() const noexcept { return iridescence_; }
        void setIridescence(float value);
        // Liquid of `volume` m^3 laid on a surface by hand (0: one particle's worth).
        void stain(glm::vec3 position, glm::vec3 normal, float volume, glm::vec3 velocity);
        void clearStains() { stains_.clear(); }
        [[nodiscard]] fluid::StainField &stains() noexcept { return stains_; }
        [[nodiscard]] const fluid::StainField &stains() const noexcept { return stains_; }
        // m^3 of liquid one particle stands for.
        [[nodiscard]] float particleVolume() const noexcept;

        // A whole liquid at once: "Blood", "Water", "Oil", "Mud" or "Rain"
        // (every property it is made of). False for an unknown name.
        bool applyPreset(std::string_view name);

        // Look --------------------------------------------------------------
        // Whether its drops cast shadows (each is a shadow-map draw: costly
        // for little at a drop's scale).
        [[nodiscard]] bool castShadows() const noexcept { return castShadows_; }
        void setCastShadows(bool value) { castShadows_ = value; }
        // Longest a moving drop's streak gets, in drawn radii (rain: long).
        [[nodiscard]] float stretchLimit() const noexcept { return stretchLimit_; }
        void setStretchLimit(float radii);
        // Drawn size of a particle over its collision size: liquid reads as
        // one surface when neighbours overlap.
        [[nodiscard]] float renderScale() const noexcept { return renderScale_; }
        void setRenderScale(float scale);
        // Seconds of motion a moving drop is stretched along (a streak).
        [[nodiscard]] float stretch() const noexcept { return stretch_; }
        void setStretch(float seconds);
        // The liquid's surface (the screen-space fluid renderer): Color is
        // the colour light takes after passing through ColorDepth metres of
        // it (blood dark red in a few millimetres, water faintly green in a
        // metre), so thin films are pale and pools deep. Opacity 0 a clear
        // liquid .. 1 an opaque one lit as Color (mud, paint). Roughness of
        // the surface, Reflectance its F0 (0.02 water), Refraction how far it
        // bends what is behind per metre of thickness, Smoothing how far (in
        // particle radii) the drops melt into one surface.
        [[nodiscard]] float colorDepth() const noexcept { return colorDepth_; }
        void setColorDepth(float metres);
        [[nodiscard]] float opacity() const noexcept { return opacity_; }
        void setOpacity(float value);
        // The colour the liquid shows lit from inside (an opaque one, or a
        // turbid one as it deepens): blood's is far darker than the red that
        // light keeps through a smear of it. Follows Color until set.
        [[nodiscard]] glm::vec3 albedo() const noexcept { return albedoSet_ ? albedo_ : material_.color; }
        void setAlbedo(glm::vec3 color);
        // Per metre: how quickly a turbid liquid (blood, milk) shows its own
        // lit Albedo as it deepens instead of what is behind (0: clear).
        [[nodiscard]] float scattering() const noexcept { return scattering_; }
        void setScattering(float perMetre);
        [[nodiscard]] float roughness() const noexcept { return roughness_; }
        void setRoughness(float value);
        [[nodiscard]] float reflectance() const noexcept { return reflectance_; }
        void setReflectance(float value);
        [[nodiscard]] float refraction() const noexcept { return refraction_; }
        void setRefraction(float value);
        [[nodiscard]] float smoothing() const noexcept { return smoothing_; }
        void setSmoothing(float radii);
        // Beer-Lambert absorption per metre per channel from Color and ColorDepth.
        [[nodiscard]] glm::vec3 absorption() const noexcept;
        // The surface the drops' shadows are cast with (a built-in material such as
        // "Water"); unset draws them in the plain default.
        [[nodiscard]] const std::optional<render::MaterialId> &materialOverride() const noexcept { return materialOverride_; }
        void setMaterialOverride(std::optional<render::MaterialId> material) { materialOverride_ = material; }

        // Pouring ------------------------------------------------------------
        // `count` particles at `position` moving at `velocity`, scattered over
        // a ball of `spread` metres and `velocitySpread` m/s (deterministic).
        // Returns how many fit under MaxParticles.
        std::size_t emit(glm::vec3 position, glm::vec3 velocity, int count, float spread, float velocitySpread);
        // A box filled at rest spacing (a pond's worth, a dam break).
        std::size_t emitBox(glm::vec3 minimum, glm::vec3 maximum, glm::vec3 velocity);
        // `count` particles scattered evenly through a box (rain over an area).
        std::size_t emitArea(glm::vec3 minimum, glm::vec3 maximum, glm::vec3 velocity, int count, float velocitySpread);
        void clear();

        // First touches since the last take, oldest first (at most kMaxImpacts
        // kept; the oldest go).
        static constexpr std::size_t kMaxImpacts = 512;
        [[nodiscard]] std::vector<fluid::Impact> takeImpacts();
        void recordImpacts(std::span<const fluid::Impact> impacts);

        [[nodiscard]] fluid::FluidSolver &solver() noexcept { return solver_; }
        [[nodiscard]] const fluid::FluidSolver &solver() const noexcept { return solver_; }
        [[nodiscard]] std::size_t particleCount() const noexcept { return solver_.particleCount(); }

    private:
        void applySettings();

        fluid::FluidMaterial material_;
        fluid::FluidSettings settings_;
        fluid::FluidSolver solver_;
        fluid::StainField stains_;
        glm::vec3 driedColor_{0.05f, 0.01f, 0.008f};
        float wetting_{0.0f};
        float iridescence_{0.0f};
        float stretchLimit_{4.0f};
        bool castShadows_{false};
        std::vector<fluid::Impact> impacts_;
        float renderScale_{1.6f};
        float stretch_{0.02f};
        float colorDepth_{0.5f};
        float opacity_{0.0f};
        float roughness_{0.05f};
        float scattering_{0.0f};
        glm::vec3 albedo_{0.5f};
        bool albedoSet_{false};
        float reflectance_{0.02f};
        float refraction_{1.5f};
        float smoothing_{2.5f};
        std::optional<render::MaterialId> materialOverride_;
        bool enabled_{true};
        std::uint32_t seed_{0x9e3779b9u};
    };
}

#endif // YORK_ENGINE_FLUID_INSTANCE_HXX
