#include "engine/fluid/fluid_instance.hxx"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace york::engine {
    namespace {
        float checked(const float value, const float lo, const float hi, const char *what) {
            if (!std::isfinite(value)) throw std::invalid_argument(std::string{what} + " must be finite");
            return std::clamp(value, lo, hi);
        }

        // xorshift32: small, fast, and the same everywhere, so an emit is
        // reproducible (headless tests, replays).
        float next(std::uint32_t &state) {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            return static_cast<float>(state & 0xFFFFFFu) / static_cast<float>(0xFFFFFF);
        }

        glm::vec3 inBall(std::uint32_t &state) {
            // Rejection sampling: uniform in the unit ball.
            for (int attempt = 0; attempt < 16; ++attempt) {
                const glm::vec3 p{next(state) * 2.0f - 1.0f, next(state) * 2.0f - 1.0f, next(state) * 2.0f - 1.0f};
                if (glm::dot(p, p) <= 1.0f) return p;
            }
            return glm::vec3{0.0f};
        }
    }

    FluidInstance::FluidInstance(std::string name)
        : Instance{{}, InstanceType::Nothing, std::move(name)} {
        material_.viscosity = 0.1f;
        material_.drag = 0.3f;
        material_.cohesion = 0.1f;
        material_.color = {0.2f, 0.45f, 0.8f};
        settings_.particleRadius = 0.02f;
        settings_.maxParticles = 4000;
        settings_.killBelowY = -100.0f;
        settings_.depositOnContact = true;
        applySettings();
        // A plain liquid's stains are water's: a soaked patch that dries away.
        fluid::StainSettings stains;
        stains.filmThickness = 0.0008f;
        stains.spreadTime = 0.6f;
        stains.dryTime = 120.0f;
        stains.residue = 0.0f;
        stains_.setSettings(stains);
        driedColor_ = glm::vec3{0.5f};
        wetting_ = 0.5f;
        // The World's own floors, walls and terrain hold it (FluidSystem);
        // the solver's built-in plane at y = 0 would be a floor that is not there.
        solver_.setGroundPlane(false);
    }

    void FluidInstance::applySettings() {
        // Two rest spacings (1.3 radii each): ~30 neighbours, as PBF wants;
        // wider is no smoother, only slower.
        settings_.smoothingRadius = settings_.particleRadius * 2.6f;
        solver_.setSettings(settings_);
        solver_.setMaterial(material_);
    }

    void FluidInstance::setColor(const glm::vec3 color) {
        material_.color = glm::clamp(color, glm::vec3{0.0f}, glm::vec3{1.0f});
        solver_.setMaterial(material_);
    }
    void FluidInstance::setViscosity(const float value) {
        material_.viscosity = checked(value, 0.0f, 1.0f, "Viscosity");
        solver_.setMaterial(material_);
    }
    void FluidInstance::setDrag(const float value) {
        material_.drag = checked(value, 0.0f, 50.0f, "Drag");
        solver_.setMaterial(material_);
    }
    void FluidInstance::setCohesion(const float value) {
        material_.cohesion = checked(value, 0.0f, 1.0f, "Cohesion");
        solver_.setMaterial(material_);
    }
    void FluidInstance::setRestitution(const float value) {
        material_.restitution = checked(value, 0.0f, 1.0f, "Restitution");
        solver_.setMaterial(material_);
    }
    void FluidInstance::setFriction(const float value) {
        material_.friction = checked(value, 0.0f, 1.0f, "Friction");
        solver_.setMaterial(material_);
    }
    void FluidInstance::setAdhesion(const float value) {
        material_.adhesion = checked(value, 0.0f, 1.0f, "Adhesion");
        solver_.setMaterial(material_);
    }
    void FluidInstance::setParticleRadius(const float metres) {
        settings_.particleRadius = checked(metres, 0.002f, 0.5f, "ParticleRadius");
        applySettings();
    }
    void FluidInstance::setMaxParticles(const int count) {
        settings_.maxParticles = static_cast<std::uint32_t>(std::clamp(count, 0, 200000));
        applySettings();
    }
    void FluidInstance::setLifetime(const float seconds) {
        settings_.lifetime = checked(seconds, 0.0f, 1.0e6f, "Lifetime");
        applySettings();
    }
    void FluidInstance::setImpactSpeed(const float speed) {
        settings_.impactSpeed = checked(speed, 0.0f, 100.0f, "ImpactSpeed");
        applySettings();
    }
    void FluidInstance::setKillOnImpact(const bool value) {
        settings_.killOnImpact = value;
        applySettings();
    }
    void FluidInstance::setSolverIterations(const int iterations) {
        settings_.solverIterations = static_cast<unsigned>(std::clamp(iterations, 0, 8));
        applySettings();
    }
    void FluidInstance::setRenderScale(const float scale) { renderScale_ = checked(scale, 0.1f, 8.0f, "RenderScale"); }
    void FluidInstance::setStretch(const float seconds) { stretch_ = checked(seconds, 0.0f, 0.5f, "Stretch"); }
    void FluidInstance::setColorDepth(const float metres) { colorDepth_ = checked(metres, 1.0e-4f, 100.0f, "ColorDepth"); }
    void FluidInstance::setOpacity(const float value) { opacity_ = checked(value, 0.0f, 1.0f, "Opacity"); }
    void FluidInstance::setRoughness(const float value) { roughness_ = checked(value, 0.0f, 1.0f, "Roughness"); }
    void FluidInstance::setAlbedo(const glm::vec3 color) {
        albedo_ = glm::clamp(color, glm::vec3{0.0f}, glm::vec3{1.0f});
        albedoSet_ = true;
    }
    void FluidInstance::setScattering(const float perMetre) {
        scattering_ = checked(perMetre, 0.0f, 10000.0f, "Scattering");
    }
    void FluidInstance::setReflectance(const float value) { reflectance_ = checked(value, 0.0f, 1.0f, "Reflectance"); }
    void FluidInstance::setRefraction(const float value) { refraction_ = checked(value, 0.0f, 20.0f, "Refraction"); }
    void FluidInstance::setSmoothing(const float radii) { smoothing_ = checked(radii, 0.0f, 10.0f, "Smoothing"); }

    void FluidInstance::setStainsEnabled(const bool value) {
        settings_.depositOnContact = value;
        applySettings();
    }
    void FluidInstance::setStainThickness(const float metres) {
        fluid::StainSettings settings = stains_.settings();
        settings.filmThickness = checked(metres, 1.0e-5f, 0.05f, "StainThickness");
        stains_.setSettings(settings);
    }
    void FluidInstance::setSpreadTime(const float seconds) {
        fluid::StainSettings settings = stains_.settings();
        settings.spreadTime = checked(seconds, 0.01f, 600.0f, "SpreadTime");
        stains_.setSettings(settings);
    }
    void FluidInstance::setDryTime(const float seconds) {
        fluid::StainSettings settings = stains_.settings();
        settings.dryTime = checked(seconds, 0.0f, 1.0e6f, "DryTime");
        stains_.setSettings(settings);
    }
    void FluidInstance::setResidue(const float value) {
        fluid::StainSettings settings = stains_.settings();
        settings.residue = checked(value, 0.0f, 1.0f, "Residue");
        stains_.setSettings(settings);
    }
    void FluidInstance::setMaxStains(const int count) {
        fluid::StainSettings settings = stains_.settings();
        settings.maxStains = static_cast<std::uint32_t>(std::clamp(count, 0, 16384));
        stains_.setSettings(settings);
    }
    void FluidInstance::setRunSpeed(const float speed) {
        fluid::StainSettings settings = stains_.settings();
        settings.runSpeed = checked(speed, 0.0f, 10.0f, "RunSpeed");
        stains_.setSettings(settings);
    }
    void FluidInstance::setDriedColor(const glm::vec3 color) {
        driedColor_ = glm::clamp(color, glm::vec3{0.0f}, glm::vec3{1.0f});
    }
    void FluidInstance::setWetting(const float value) { wetting_ = checked(value, 0.0f, 1.0f, "Wetting"); }
    void FluidInstance::setIridescence(const float value) { iridescence_ = checked(value, 0.0f, 1.0f, "Iridescence"); }
    void FluidInstance::setStretchLimit(const float radii) { stretchLimit_ = checked(radii, 1.0f, 200.0f, "StretchLimit"); }

    float FluidInstance::particleVolume() const noexcept {
        const float r = settings_.particleRadius;
        return 4.0f / 3.0f * 3.14159265f * r * r * r;
    }

    void FluidInstance::stain(const glm::vec3 position, const glm::vec3 normal, const float volume,
                              const glm::vec3 velocity) {
        if (!std::isfinite(position.x + position.y + position.z) || !std::isfinite(normal.x + normal.y + normal.z))
            throw std::invalid_argument("Stain needs a finite position and normal");
        const float amount = std::isfinite(volume) && volume > 0.0f ? volume : particleVolume();
        stains_.deposit(position, normal, velocity, amount, 0);
    }

    bool FluidInstance::applyPreset(const std::string_view name) {
        // Every number a liquid is made of. Colours are linear.
        struct Preset {
            std::string_view name;
            glm::vec3 color; float colorDepth; float scattering; glm::vec3 albedo; float opacity;
            float roughness, reflectance, refraction, smoothing;
            float viscosity, drag, cohesion, restitution, friction, adhesion;
            float radius; int iterations; float renderScale, stretch, stretchLimit, lifetime;
            float film, spread, dry, residue; glm::vec3 dried; float wetting, iridescence; int maxStains;
        };
        static constexpr Preset kPresets[]{
            // Light through 3 mm keeps Color: a smear red, a pool nearly
            // black; turbid, glossy; dries over minutes to a brown-black crust.
            {"Blood", {0.45f, 0.02f, 0.025f}, 0.003f, 220.0f, {0.07f, 0.004f, 0.005f}, 0.0f,
             0.08f, 0.025f, 0.6f, 3.0f,
             0.35f, 0.6f, 0.35f, 0.0f, 0.85f, 0.7f,
             0.008f, 4, 1.4f, 0.025f, 4.0f, 10.0f,
             0.0012f, 1.4f, 240.0f, 1.0f, {0.035f, 0.005f, 0.004f}, 0.15f, 0.0f, 1024},
            // Clear, runs freely, soaks and darkens what it lies on, then
            // evaporates away.
            {"Water", {0.80f, 0.93f, 0.95f}, 0.6f, 0.0f, {0.5f, 0.5f, 0.5f}, 0.0f,
             0.02f, 0.02f, 2.0f, 3.0f,
             0.05f, 0.2f, 0.2f, 0.0f, 0.3f, 0.2f,
             0.01f, 4, 1.4f, 0.02f, 4.0f, 0.0f,
             0.0008f, 0.5f, 90.0f, 0.0f, {0.5f, 0.5f, 0.5f}, 0.65f, 0.0f, 1024},
            // Engine oil: amber when thin, black in a pool, spreading slowly
            // into a slick with a rainbow sheen, and never drying.
            {"Oil", {0.35f, 0.18f, 0.04f}, 0.001f, 60.0f, {0.012f, 0.008f, 0.004f}, 0.0f,
             0.04f, 0.045f, 1.0f, 3.0f,
             0.6f, 0.8f, 0.3f, 0.0f, 0.6f, 0.5f,
             0.008f, 4, 1.4f, 0.02f, 4.0f, 0.0f,
             0.0006f, 4.0f, 0.0f, 1.0f, {0.02f, 0.016f, 0.01f}, 0.35f, 1.0f, 1024},
            // Opaque, thick, slow; dries pale.
            {"Mud", {0.3f, 0.2f, 0.12f}, 0.002f, 0.0f, {0.11f, 0.075f, 0.045f}, 1.0f,
             0.35f, 0.02f, 0.0f, 3.0f,
             0.75f, 1.2f, 0.4f, 0.0f, 0.9f, 0.6f,
             0.012f, 4, 1.4f, 0.01f, 4.0f, 0.0f,
             0.002f, 2.5f, 180.0f, 1.0f, {0.2f, 0.16f, 0.12f}, 0.4f, 0.0f, 1024},
            // Free-falling drops drawn as long thin streaks; each one that
            // lands wets a spot that soon dries.
            // A raindrop is a few mm; on dry stone it soaks a spot a
            // centimetre or two across (a film of ~0.1 mm).
            {"Rain", {0.82f, 0.92f, 0.95f}, 0.8f, 10.0f, {0.7f, 0.72f, 0.75f}, 0.0f,
             0.02f, 0.02f, 1.0f, 1.0f,
             0.0f, 0.05f, 0.0f, 0.0f, 0.3f, 0.0f,
             0.0015f, 0, 1.3f, 0.03f, 60.0f, 4.0f,
             0.0001f, 0.2f, 8.0f, 0.0f, {0.5f, 0.5f, 0.5f}, 0.7f, 0.0f, 2048},
        };
        for (const Preset &preset : kPresets) {
            if (preset.name != name) continue;
            material_.color = preset.color;
            colorDepth_ = preset.colorDepth;
            scattering_ = preset.scattering;
            albedo_ = preset.albedo;
            albedoSet_ = true;
            opacity_ = preset.opacity;
            roughness_ = preset.roughness;
            reflectance_ = preset.reflectance;
            refraction_ = preset.refraction;
            smoothing_ = preset.smoothing;
            material_.viscosity = preset.viscosity;
            material_.drag = preset.drag;
            material_.cohesion = preset.cohesion;
            material_.restitution = preset.restitution;
            material_.friction = preset.friction;
            material_.adhesion = preset.adhesion;
            settings_.particleRadius = preset.radius;
            settings_.solverIterations = static_cast<unsigned>(preset.iterations);
            settings_.lifetime = preset.lifetime;
            settings_.depositOnContact = true;
            renderScale_ = preset.renderScale;
            stretch_ = preset.stretch;
            stretchLimit_ = preset.stretchLimit;
            fluid::StainSettings stains = stains_.settings();
            stains.filmThickness = preset.film;
            stains.spreadTime = preset.spread;
            stains.dryTime = preset.dry;
            stains.residue = preset.residue;
            stains.maxStains = static_cast<std::uint32_t>(preset.maxStains);
            // Thick liquids creep down a wall; water streams.
            stains.runSpeed = 0.35f * (1.0f - 0.75f * preset.viscosity);
            stains_.setSettings(stains);
            driedColor_ = preset.dried;
            wetting_ = preset.wetting;
            iridescence_ = preset.iridescence;
            applySettings();
            return true;
        }
        return false;
    }

    glm::vec3 FluidInstance::absorption() const noexcept {
        // exp(-a * depth) = colour: a = -ln(colour) / depth (a colour channel
        // of 0 would be infinitely dark; it is held just above).
        const glm::vec3 kept = glm::clamp(material_.color, glm::vec3{1.0e-4f}, glm::vec3{1.0f});
        return -glm::log(kept) / colorDepth_;
    }

    std::size_t FluidInstance::emit(const glm::vec3 position, const glm::vec3 velocity, const int count,
                                    const float spread, const float velocitySpread) {
        if (!std::isfinite(position.x + position.y + position.z) || !std::isfinite(velocity.x + velocity.y + velocity.z))
            throw std::invalid_argument("Emit needs a finite position and velocity");
        const float scatter = std::isfinite(spread) ? std::max(spread, 0.0f) : 0.0f;
        const float jitter = std::isfinite(velocitySpread) ? std::max(velocitySpread, 0.0f) : 0.0f;
        std::size_t added = 0;
        for (int i = 0; i < count; ++i) {
            const glm::vec3 at = position + inBall(seed_) * scatter;
            const glm::vec3 moving = velocity + inBall(seed_) * jitter;
            if (!solver_.addParticle(at, moving)) break;
            ++added;
        }
        return added;
    }

    std::size_t FluidInstance::emitBox(const glm::vec3 minimum, const glm::vec3 maximum, const glm::vec3 velocity) {
        return solver_.emit({glm::min(minimum, maximum), glm::max(minimum, maximum), velocity});
    }

    std::size_t FluidInstance::emitArea(const glm::vec3 minimum, const glm::vec3 maximum, const glm::vec3 velocity,
                                        const int count, const float velocitySpread) {
        if (!std::isfinite(minimum.x + minimum.y + minimum.z + maximum.x + maximum.y + maximum.z)
            || !std::isfinite(velocity.x + velocity.y + velocity.z))
            throw std::invalid_argument("EmitArea needs a finite box and velocity");
        const glm::vec3 low = glm::min(minimum, maximum);
        const glm::vec3 size = glm::max(minimum, maximum) - low;
        const float jitter = std::isfinite(velocitySpread) ? std::max(velocitySpread, 0.0f) : 0.0f;
        std::size_t added = 0;
        for (int i = 0; i < count; ++i) {
            const glm::vec3 at = low + size * glm::vec3{next(seed_), next(seed_), next(seed_)};
            if (!solver_.addParticle(at, velocity + inBall(seed_) * jitter)) break;
            ++added;
        }
        return added;
    }

    void FluidInstance::clear() {
        solver_.clear();
        impacts_.clear();
    }

    std::vector<fluid::Impact> FluidInstance::takeImpacts() {
        std::vector<fluid::Impact> taken;
        taken.swap(impacts_);
        return taken;
    }

    void FluidInstance::recordImpacts(const std::span<const fluid::Impact> impacts) {
        impacts_.insert(impacts_.end(), impacts.begin(), impacts.end());
        if (impacts_.size() > kMaxImpacts)
            impacts_.erase(impacts_.begin(), impacts_.begin() + static_cast<std::ptrdiff_t>(impacts_.size() - kMaxImpacts));
    }
}
