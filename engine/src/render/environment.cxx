#include "engine/render/environment.hxx"

#include <algorithm>
#include <cmath>

#include <glm/gtc/constants.hpp>

#include "engine/core/world/world.hxx"
#include "engine/render/effect_instances.hxx"
#include "engine/render/environment_instances.hxx"

#include <typeinfo>

namespace york::engine {
    namespace {
        // Must match atmosphere.glsl.
        constexpr float kGroundRadius = 6360000.0f;
        constexpr float kTopRadius = 6460000.0f;
        constexpr glm::vec3 kRayleigh{5.802e-6f, 13.558e-6f, 33.1e-6f};
        constexpr float kRayleighHeight = 8000.0f;
        constexpr float kMieExtinction = 4.40e-6f;
        constexpr float kMieHeight = 1200.0f;
        constexpr glm::vec3 kOzone{0.650e-6f, 1.881e-6f, 0.085e-6f};

        [[nodiscard]] float smooth(const float low, const float high, const float x) {
            const float t = std::clamp((x - low) / (high - low), 0.0f, 1.0f);
            return t * t * (3.0f - 2.0f * t);
        }

        template <typename T>
        void erase(std::vector<T *> &list, Instance &instance) {
            std::erase_if(list, [&](T *item) { return static_cast<Instance *>(item) == &instance; });
        }
    }

    glm::vec3 sunPathDirection(const float clockHours, const float latitudeDegrees, const float dayOfYear) {
        const float declination = glm::radians(23.44f) * std::sin(glm::two_pi<float>() * (284.0f + dayOfYear) / 365.0f);
        const float hourAngle = glm::radians(15.0f * (clockHours - 12.0f));
        const float latitude = glm::radians(latitudeDegrees);
        const float sinElevation = std::sin(latitude) * std::sin(declination) +
                                   std::cos(latitude) * std::cos(declination) * std::cos(hourAngle);
        const float elevation = std::asin(std::clamp(sinElevation, -1.0f, 1.0f));
        // Azimuth from north toward east.
        const float azimuth = std::atan2(-std::sin(hourAngle),
                                         std::tan(declination) * std::cos(latitude) -
                                             std::sin(latitude) * std::cos(hourAngle));
        return glm::normalize(glm::vec3{std::cos(elevation) * std::sin(azimuth), std::sin(elevation),
                                        -std::cos(elevation) * std::cos(azimuth)});
    }

    glm::vec3 atmosphericTransmittance(glm::vec3 direction, const float rayleigh, const float mie) {
        direction = glm::normalize(direction);
        const glm::vec3 origin{0.0f, kGroundRadius + 2.0f, 0.0f};
        // Below the horizon the planet blocks the light.
        const float r = glm::length(origin);
        const float horizon = -std::sqrt(std::max(1.0f - (kGroundRadius / r) * (kGroundRadius / r), 0.0f));
        if (glm::dot(origin, direction) / r < horizon)
            return glm::vec3{0.0f};
        const float b = glm::dot(origin, direction);
        const float c = glm::dot(origin, origin) - kTopRadius * kTopRadius;
        const float distance = -b + std::sqrt(std::max(b * b - c, 0.0f));
        constexpr int steps = 48;
        const float stepSize = distance / static_cast<float>(steps);
        glm::vec3 opticalDepth{0.0f};
        for (int i = 0; i < steps; ++i) {
            const glm::vec3 p = origin + direction * (stepSize * (static_cast<float>(i) + 0.5f));
            const float height = glm::length(p) - kGroundRadius;
            const float ozone = std::max(0.0f, 1.0f - std::abs(height - 25000.0f) / 15000.0f);
            opticalDepth += kRayleigh * rayleigh * std::exp(-height / kRayleighHeight) +
                            glm::vec3{kMieExtinction * mie * std::exp(-height / kMieHeight)} + kOzone * ozone;
        }
        return glm::exp(-opticalDepth * stepSize);
    }

    Environment::Environment(World &world) : world_{world} {
        // Fired once per (parent, descendant) pair of an added subtree.
        added_ = world_.DescendantAdded.connect([this](Instance *, Instance *descendant) {
            if (descendant != nullptr) track(*descendant);
        });
        removing_ = world_.DescendantRemoving.connect([this](Instance *, Instance *descendant) {
            if (descendant != nullptr) untrack(*descendant);
        });
        for (Instance *descendant : world_.descendants())
            track(*descendant);
    }

    Environment::~Environment() {
        added_.disconnect();
        removing_.disconnect();
    }

    void Environment::track(Instance &instance) {
        const auto add = [](auto &list, auto *item) {
            if (std::find(list.begin(), list.end(), item) == list.end()) list.push_back(item);
        };
        if (auto *sky = dynamic_cast<SkyInstance *>(&instance)) add(skies_, sky);
        else if (auto *atmosphere = dynamic_cast<AtmosphereInstance *>(&instance)) add(atmospheres_, atmosphere);
        else if (auto *clouds = dynamic_cast<CloudsInstance *>(&instance)) add(clouds_, clouds);
        else if (auto *probes = dynamic_cast<LightProbesInstance *>(&instance)) add(probes_, probes);
        else if (auto *effect = dynamic_cast<PostEffectInstance *>(&instance)) add(effects_, effect);
    }

    void Environment::untrack(Instance &instance) {
        erase(skies_, instance);
        erase(atmospheres_, instance);
        erase(clouds_, instance);
        erase(probes_, instance);
        erase(effects_, instance);
    }

    void Environment::update(const float deltaSeconds) {
        time_ += deltaSeconds;
        if (SkyInstance *current = sky(); current != nullptr && current->dayLength() > 0.0f)
            current->setClockTime(current->clockTime() + deltaSeconds * 24.0f / (current->dayLength() * 60.0f));
        // Noise is sampled at position + offset: moving the offset against
        // the wind carries the clouds with it.
        const glm::vec3 wind = world_.globalWind();
        cloudOffset_ -= glm::vec2{wind.x, wind.z} * deltaSeconds;
        // Wrap within float precision by a whole number of every cloud noise
        // tile (19.2 km shape, 1.2 km detail, 76.8 km weather;
        // all divide 76.8 km, which keeps float precision fine), so it never jumps.
        cloudOffset_ = glm::mod(cloudOffset_, glm::vec2{kCloudOffsetPeriod});
    }

    void Environment::applyPost(render::PostProcessSettings &post) const {
        std::vector<const std::type_info *> applied;
        for (const PostEffectInstance *effect : effects_) {
            if (!effect->enabled())
                continue;
            const std::type_info &kind = typeid(*effect);
            if (std::find(applied.begin(), applied.end(), &kind) != applied.end())
                continue;
            applied.push_back(&kind);
            effect->apply(post);
        }
    }

    bool Environment::apply(render::SkySettings &settings, std::vector<types::Light> &lights) const {
        const SkyInstance *current = sky();
        if (current == nullptr)
            return false;
        const AtmosphereInstance *air = atmospheres_.empty() ? nullptr : atmospheres_.front();
        const CloudsInstance *layer = clouds_.empty() ? nullptr : clouds_.front();

        settings = {};
        settings.enabled = true;
        settings.time = time_;
        settings.sunDirection = sunPathDirection(current->clockTime(), current->geographicLatitude(), current->dayOfYear());
        // The moon trails the sun by its phase: full (0.5) rises at sunset.
        settings.moonDirection = sunPathDirection(current->clockTime() - current->moonPhase() * 24.0f,
                                                  current->geographicLatitude(), current->dayOfYear());
        settings.sunIlluminance = current->sunBrightness();
        settings.moonIlluminance = current->moonBrightness();
        settings.sunAngularRadius = glm::radians(current->sunAngularSize()) * 0.5f;
        settings.moonAngularRadius = glm::radians(current->moonAngularSize()) * 0.5f;
        settings.ambientIntensity = current->ambientIntensity();
        const float sunElevation = glm::degrees(std::asin(settings.sunDirection.y));
        // Stars come out through twilight.
        settings.starIntensity = current->starBrightness() * smooth(-4.0f, -14.0f, sunElevation);
        if (air != nullptr) {
            settings.rayleigh = air->density();
            settings.mie = air->haze();
            settings.mieAnisotropy = air->glare();
            settings.fogDensity = air->fogDensity();
            settings.fogHeightFalloff = air->fogHeightFalloff();
            settings.fogBaseHeight = air->fogBaseHeight();
            settings.fogAlbedo = air->fogColor();
            settings.volumetricStrength = air->lightShafts();
            settings.volumetricDistance = air->fogDistance();
            settings.lampGlow = air->lampGlow();
            settings.wetness = air->wetness();
            settings.rain = air->rain();
        }
        if (layer != nullptr && layer->enabled()) {
            settings.clouds = true;
            settings.cloudCover = layer->cover();
            settings.cloudDensity = layer->density();
            settings.cloudAltitude = layer->altitude();
            settings.cloudThickness = layer->thickness();
            settings.cloudColor = layer->color();
        }
        for (const LightProbesInstance *probes : probes_)
            if (probes->enabled() && probes->volume()) {
                settings.probes = probes->volume();
                settings.probeStrength = probes->strength();
                break;
            }
        settings.cloudOffset = cloudOffset_;
        settings.wind = world_.globalWind();

        // One shadowed light: the sun by day, the moon by night.
        types::Light body;
        body.type = types::LightType::Directional;
        body.castsShadows = true;
        body.shadowRadius = current->shadowDistance();
        body.distance = current->shadowDistance() * 2.5f + 50.0f;
        if (sunElevation > -3.0f) {
            body.directionToLight = settings.sunDirection;
            body.color = atmosphericTransmittance(settings.sunDirection, settings.rayleigh, settings.mie);
            body.intensity = current->sunBrightness() * smooth(-3.0f, 1.0f, sunElevation);
        } else {
            // Moonlight: bluish to the dark-adapted eye, lit by the phase.
            const float lit = 0.5f * (1.0f - std::cos(glm::two_pi<float>() * current->moonPhase()));
            body.directionToLight = settings.moonDirection;
            body.color = glm::vec3{0.62f, 0.72f, 1.0f} *
                         atmosphericTransmittance(settings.moonDirection, settings.rayleigh, settings.mie);
            body.intensity = current->moonBrightness() * lit *
                             smooth(-3.0f, 2.0f, glm::degrees(std::asin(settings.moonDirection.y)));
        }
        lights.insert(lights.begin(), body);
        if (lights.size() > types::kMaxFrameLights)
            lights.resize(types::kMaxFrameLights);
        return true;
    }
}
