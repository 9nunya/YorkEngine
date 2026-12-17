#include "engine/fluid/fluid_material.hxx"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace york::engine {
    namespace {
        float checked(const float value, const float lo, const float hi, const char *what) {
            if (!std::isfinite(value))
                throw std::invalid_argument(std::string{what} + " must be finite");
            return std::clamp(value, lo, hi);
        }

        glm::vec3 linear(const glm::vec3 srgb) {
            glm::vec3 out;
            for (int i = 0; i < 3; ++i) {
                const float c = std::clamp(srgb[i], 0.0f, 1.0f);
                out[i] = c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
            }
            return out;
        }

        // Every number a liquid is made of. Color is sRGB, the rest linear.
        struct Preset {
            std::string_view name;
            float density, viscosity, flowIndex, yieldStress, elasticity, surfaceTension, bulkModulus, tensile;
            glm::vec3 color;
            float absorption, opacity, ior, roughness, reflectance, scattering;
            glm::vec3 albedo;
            float film, spread, dry, residue;
            glm::vec3 dried;
            float wetting, iridescence;
        };

        constexpr Preset kPresetValues[]{
            // Clear with a faint blue-green body: a 10 cm pour keeps about
            // half its red, so it reads as water, not glass. Soaks and
            // darkens what it lies on, then evaporates.
            {"Water", 1000.0f, 0.001f, 1.0f, 0.0f, 0.0f, 0.072f, 50000.0f, 20.0f,
             {0.62f, 0.86f, 0.84f}, 7.0f, 0.0f, 1.33f, 0.02f, 0.02f, 0.0f, {0.5f, 0.5f, 0.5f},
             0.0008f, 0.5f, 90.0f, 0.0f, {0.5f, 0.5f, 0.5f}, 0.65f, 0.0f},
            // Light through 3 mm keeps Color: a smear red, a pool nearly
            // black; turbid and glossy. Viscosity 0.02 Pa*s (5x real) so it
            // reads thicker than water at the solver's resolution. Dries over
            // minutes to a brown-black crust.
            {"Blood", 1060.0f, 0.02f, 1.0f, 0.0f, 0.0f, 0.058f, 53000.0f, 30.0f,
             {0.70f, 0.15f, 0.17f}, 333.0f, 0.0f, 1.35f, 0.08f, 0.025f, 220.0f, {0.07f, 0.004f, 0.005f},
             0.0012f, 1.4f, 240.0f, 1.0f, {0.035f, 0.005f, 0.004f}, 0.15f, 0.0f},
            // 10 Pa*s: a pour falls slowly, piles and coils; golden when
            // thin, amber in a pool. Never dries.
            {"Honey", 1420.0f, 10.0f, 1.0f, 0.0f, 0.0f, 0.05f, 70000.0f, 200.0f,
             {0.93f, 0.68f, 0.24f}, 45.0f, 0.0f, 1.49f, 0.04f, 0.04f, 6.0f, {0.45f, 0.2f, 0.02f},
             0.002f, 6.0f, 0.0f, 1.0f, {0.55f, 0.3f, 0.04f}, 0.2f, 0.0f},
            // An elastic gel (shear modulus 4 kPa) that yields at 800 Pa: a
            // block wobbles and holds its shape. Red jelly, slightly turbid.
            {"Gelatin", 1050.0f, 2.0f, 1.0f, 800.0f, 4000.0f, 0.05f, 50000.0f, 2000.0f,
             {0.92f, 0.22f, 0.26f}, 30.0f, 0.0f, 1.35f, 0.05f, 0.03f, 12.0f, {0.4f, 0.02f, 0.03f},
             0.0005f, 1.0f, 30.0f, 0.0f, {0.5f, 0.5f, 0.5f}, 0.1f, 0.0f},
            // Engine oil: amber when thin, black in a pool, a slick with a
            // rainbow sheen that never dries.
            {"Oil", 900.0f, 0.2f, 1.0f, 0.0f, 0.0f, 0.032f, 40000.0f, 20.0f,
             {0.63f, 0.46f, 0.22f}, 1000.0f, 0.0f, 1.47f, 0.04f, 0.045f, 60.0f, {0.012f, 0.008f, 0.004f},
             0.0006f, 4.0f, 0.0f, 1.0f, {0.02f, 0.016f, 0.01f}, 0.35f, 1.0f},
            // Opaque, thick and shear-thinning with a yield stress: it piles
            // up instead of levelling. Dries pale.
            {"Mud", 1700.0f, 5.0f, 0.5f, 60.0f, 0.0f, 0.05f, 80000.0f, 50.0f,
             {0.45f, 0.33f, 0.22f}, 500.0f, 1.0f, 1.33f, 0.35f, 0.02f, 0.0f, {0.11f, 0.075f, 0.045f},
             0.002f, 2.5f, 180.0f, 1.0f, {0.2f, 0.16f, 0.12f}, 0.4f, 0.0f},
        };
    }

    FluidMaterialInstance::FluidMaterialInstance(std::string name)
        : Instance{{}, InstanceType::Nothing, std::move(name)} {
        setPreset("Water");
    }

    void FluidMaterialInstance::setPreset(const std::string_view name) {
        if (name == "Custom") {
            custom();
            return;
        }
        for (const Preset &p : kPresetValues) {
            if (p.name != name)
                continue;
            preset_ = std::string{name};
            density_ = p.density;
            viscosity_ = p.viscosity;
            flowIndex_ = p.flowIndex;
            yieldStress_ = p.yieldStress;
            elasticity_ = p.elasticity;
            surfaceTension_ = p.surfaceTension;
            bulkModulus_ = p.bulkModulus;
            tensileStrength_ = p.tensile;
            color_ = p.color;
            absorption_ = p.absorption;
            opacity_ = p.opacity;
            indexOfRefraction_ = p.ior;
            roughness_ = p.roughness;
            reflectance_ = p.reflectance;
            scattering_ = p.scattering;
            albedo_ = p.albedo;
            albedoFromColor_ = false;
            stains_.filmThickness = p.film;
            stains_.spreadTime = p.spread;
            stains_.dryTime = p.dry;
            stains_.residue = p.residue;
            // Thick liquids creep down a wall; water streams.
            stains_.runSpeed = 0.35f / (1.0f + 3.0f * std::sqrt(p.viscosity));
            driedColor_ = p.dried;
            wetting_ = p.wetting;
            iridescence_ = p.iridescence;
            return;
        }
        throw std::invalid_argument("Preset must be Custom, Water, Blood, Honey, Gelatin, Oil or Mud");
    }

    void FluidMaterialInstance::setDensity(const float value) {
        const float next = checked(value, 1.0f, 4000.0f, "Density");
        if (next != density_) {
            density_ = next;
            custom();
        }
    }
    void FluidMaterialInstance::setViscosity(const float value) {
        const float next = checked(value, 0.0f, 1000.0f, "Viscosity");
        if (next != viscosity_) {
            viscosity_ = next;
            custom();
        }
    }
    void FluidMaterialInstance::setYieldStress(const float value) {
        const float next = checked(value, 0.0f, 1.0e5f, "YieldStress");
        if (next != yieldStress_) {
            yieldStress_ = next;
            custom();
        }
    }
    void FluidMaterialInstance::setElasticity(const float value) {
        const float next = checked(value, 0.0f, 1.0e6f, "Elasticity");
        if (next != elasticity_) {
            elasticity_ = next;
            custom();
        }
    }
    void FluidMaterialInstance::setSurfaceTension(const float value) {
        const float next = checked(value, 0.0f, 1.0f, "SurfaceTension");
        if (next != surfaceTension_) {
            surfaceTension_ = next;
            custom();
        }
    }
    void FluidMaterialInstance::setColor(const glm::vec3 color) {
        if (!std::isfinite(color.x + color.y + color.z))
            throw std::invalid_argument("Color must be finite");
        const glm::vec3 next = glm::clamp(color, glm::vec3{0.0f}, glm::vec3{1.0f});
        if (next == color_)
            return;
        color_ = next;
        // A colour of one's own: the lit-from-inside colour follows it.
        albedoFromColor_ = true;
        custom();
    }
    void FluidMaterialInstance::setAbsorption(const float perMetre) {
        const float next = checked(perMetre, 0.0f, 10000.0f, "Absorption");
        if (next != absorption_) {
            absorption_ = next;
            custom();
        }
    }
    void FluidMaterialInstance::setOpacity(const float value) {
        const float next = checked(value, 0.0f, 1.0f, "Opacity");
        if (next != opacity_) {
            opacity_ = next;
            custom();
        }
    }
    void FluidMaterialInstance::setIndexOfRefraction(const float value) {
        const float next = checked(value, 1.0f, 2.5f, "IndexOfRefraction");
        if (next != indexOfRefraction_) {
            indexOfRefraction_ = next;
            custom();
        }
    }
    void FluidMaterialInstance::setRoughness(const float value) {
        const float next = checked(value, 0.0f, 1.0f, "Roughness");
        if (next != roughness_) {
            roughness_ = next;
            custom();
        }
    }

    ::york::fluid::Material FluidMaterialInstance::solverMaterial() const noexcept {
        // A heavier liquid gets a stiffer equation of state, so every preset
        // compresses alike (sound speed ~7 m/s, the solver's substep budget).
        return ::york::fluid::Material{
            .density = density_,
            .viscosity = viscosity_,
            .flowIndex = flowIndex_,
            .yieldStress = yieldStress_,
            .bulkModulus = bulkModulus_,
            .tensileStrength = tensileStrength_,
            .surfaceTension = surfaceTension_,
            .shearModulus = elasticity_,
            .fractureStretch = preset_ == "Gelatin" ? ::york::fluid::Material::gelatin().fractureStretch : 0.0f,
        };
    }

    glm::vec3 FluidMaterialInstance::extinction() const noexcept {
        // exp(-a / Absorption) = colour: a = -ln(colour) * Absorption (a
        // channel of 0 would be infinitely dark; it is held just above).
        const glm::vec3 kept = glm::clamp(linear(color_), glm::vec3{1.0e-4f}, glm::vec3{1.0f});
        return -glm::log(kept) * absorption_;
    }

    glm::vec3 FluidMaterialInstance::albedo() const noexcept {
        return albedoFromColor_ ? linear(color_) * (opacity_ > 0.5f ? 1.0f : 0.25f) : albedo_;
    }

    ::york::fluid::SurfaceMaterial FluidMaterialInstance::surfaceMaterial(const bool stains) const noexcept {
        ::york::fluid::SurfaceMaterial m;
        // Surface tension holds a puddle a few films deep (water ~3 mm,
        // blood ~5, honey ~8); a drained surface keeps a fraction of a film.
        m.poolDepth = std::max(stains_.filmThickness * 4.0f, 5.0e-4f);
        m.filmDepth = stains_.filmThickness * 0.15f;
        m.viscosity = viscosity_ / std::max(density_, 1.0f);
        // A pool dries in its material's dry time (game time, not the hours
        // a real one takes).
        m.evaporation = stains_.dryTime > 0.0f ? m.poolDepth / stains_.dryTime : 0.0f;
        // A quarter of a residue-leaving liquid's volume is solids (blood ~0.2).
        m.solids = stains ? 0.25f * stains_.residue : 0.0f;
        m.stainColor = stainColor();
        m.driedColor = glm::clamp(driedColor_, glm::vec3{0.0f}, glm::vec3{1.0f});
        m.staining = stains && (opacity_ > 0.5f || scattering_ > 50.0f) ? 1.0f : 0.0f;
        return m;
    }

    glm::vec3 FluidMaterialInstance::stainColor() const noexcept {
        // What it leaves on a surface: its lit colour for an opaque or turbid
        // liquid, its transmitted colour for a clear one.
        if (opacity_ > 0.5f || scattering_ > 50.0f)
            return glm::clamp(glm::mix(albedo(), linear(color_), 0.5f), glm::vec3{0.0f}, glm::vec3{1.0f});
        return glm::clamp(linear(color_), glm::vec3{0.0f}, glm::vec3{1.0f});
    }
}
