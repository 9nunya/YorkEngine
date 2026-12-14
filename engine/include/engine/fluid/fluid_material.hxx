#ifndef YORK_ENGINE_FLUID_MATERIAL_HXX
#define YORK_ENGINE_FLUID_MATERIAL_HXX

#include <span>
#include <string>
#include <string_view>

#include <glm/glm.hpp>

#include "engine/core/instance.hxx"
#include "engine/fluid/fluid_wall_runs.hxx"
#include "fluid/surface_layer.hxx"
#include "fluid/mpm_solver.hxx"

namespace york::engine {
    // What a liquid is made of (YorkFluid's FluidMaterial): its physics, as
    // the GPU solver takes them, and its look. A Fluid uses the one its
    // Material property names (or its first FluidMaterial child). Setting
    // Preset to a named liquid sets every property to that liquid's, along
    // with the values behind it that have no property of their own (the
    // stiffness, the colour a turbid liquid shows from inside, how its stains
    // dry); changing any property afterwards makes it "Custom".
    //
    // Physical values are real-world ones (SI units). The solver's resolution
    // (7.5 mm particles) cannot show viscosities below about 0.01 Pa*s
    // apart; honey (10 Pa*s) flows about 15 times slower than water.
    class FluidMaterialInstance final : public Instance {
    public:
        // The presets, in the order the Preset property lists them.
        static constexpr std::string_view kPresets[]{"Custom", "Water", "Blood", "Honey", "Gelatin", "Oil", "Mud"};

        explicit FluidMaterialInstance(std::string name = "FluidMaterial");

        [[nodiscard]] const std::string &preset() const noexcept { return preset_; }
        // A name from kPresets; "Custom" keeps the values. Throws
        // std::invalid_argument for any other name.
        void setPreset(std::string_view name);

        // kg/m^3 (1..4000).
        [[nodiscard]] float density() const noexcept { return density_; }
        void setDensity(float value);
        // Pa*s: water 0.001, blood 0.004 (drawn as 0.02), honey 10.
        [[nodiscard]] float viscosity() const noexcept { return viscosity_; }
        void setViscosity(float value);
        // Pa: below this stress it does not flow (mud, a gel).
        [[nodiscard]] float yieldStress() const noexcept { return yieldStress_; }
        void setYieldStress(float value);
        // Pa: shear modulus. Above 0 the material is an elastic solid until
        // it yields (gelatin: it wobbles and holds its shape).
        [[nodiscard]] float elasticity() const noexcept { return elasticity_; }
        void setElasticity(float value);
        // N/m: water 0.072.
        [[nodiscard]] float surfaceTension() const noexcept { return surfaceTension_; }
        void setSurfaceTension(float value);

        // The colour light keeps after passing through 1 / Absorption metres
        // of it (sRGB, as every Color3): a thin film pale, a pool deep.
        [[nodiscard]] const glm::vec3 &color() const noexcept { return color_; }
        void setColor(glm::vec3 color);
        // Per metre: how strongly it tints what is seen through it.
        [[nodiscard]] float absorption() const noexcept { return absorption_; }
        void setAbsorption(float perMetre);
        // 0 a clear liquid .. 1 an opaque one lit as its colour (mud, paint).
        [[nodiscard]] float opacity() const noexcept { return opacity_; }
        void setOpacity(float value);
        [[nodiscard]] float indexOfRefraction() const noexcept { return indexOfRefraction_; }
        void setIndexOfRefraction(float value);
        [[nodiscard]] float roughness() const noexcept { return roughness_; }
        void setRoughness(float value);

        // ---- What the engine makes of it -----------------------------------
        // The solver's material (fluid/mpm_solver.hxx).
        [[nodiscard]] ::york::fluid::Material solverMaterial() const noexcept;
        // Beer-Lambert extinction per metre per channel (linear).
        [[nodiscard]] glm::vec3 extinction() const noexcept;
        // Linear albedo of an opaque or turbid body of it, and how quickly
        // (per metre) a turbid one shows it as it deepens.
        [[nodiscard]] glm::vec3 albedo() const noexcept;
        [[nodiscard]] float scattering() const noexcept { return scattering_; }
        [[nodiscard]] float reflectance() const noexcept { return reflectance_; }
        // The linear colour it leaves on what it stains (MeshPart:Stain).
        [[nodiscard]] glm::vec3 stainColor() const noexcept;
        // How it runs down walls: film thickness, drying and residue.
        [[nodiscard]] const fluid::WallRunSettings &wallRunSettings() const noexcept { return stains_; }
        // How it lies on the ground as a film or pool (the surface layer):
        // pool depth, viscosity, evaporation, residue, stain colours.
        // `stains` false: it leaves no residue and stains no grass.
        [[nodiscard]] ::york::fluid::SurfaceMaterial surfaceMaterial(bool stains) const noexcept;
        [[nodiscard]] const glm::vec3 &driedColor() const noexcept { return driedColor_; }
        [[nodiscard]] float wetting() const noexcept { return wetting_; }
        [[nodiscard]] float iridescence() const noexcept { return iridescence_; }

    private:
        void custom() { preset_ = "Custom"; }

        std::string preset_{"Water"};
        float density_{1000.0f};
        float viscosity_{0.001f};
        float yieldStress_{0.0f};
        float elasticity_{0.0f};
        float surfaceTension_{0.072f};
        glm::vec3 color_{0.7f, 0.9f, 0.88f};
        float absorption_{6.0f};
        float opacity_{0.0f};
        float indexOfRefraction_{1.33f};
        float roughness_{0.02f};
        // Behind the properties (set by presets).
        float flowIndex_{1.0f};
        float bulkModulus_{50000.0f};
        float tensileStrength_{20.0f};
        float scattering_{0.0f};
        glm::vec3 albedo_{0.5f};
        bool albedoFromColor_{true};
        float reflectance_{0.02f};
        fluid::WallRunSettings stains_{};
        glm::vec3 driedColor_{0.5f};
        float wetting_{0.65f};
        float iridescence_{0.0f};
    };
}

#endif // YORK_ENGINE_FLUID_MATERIAL_HXX
