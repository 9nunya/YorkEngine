#ifndef YORK_ENGINE_ENVIRONMENT_HXX
#define YORK_ENGINE_ENVIRONMENT_HXX

#include <vector>

#include <glm/glm.hpp>

#include "engine/core/event.hxx"
#include "render/render_frame.hxx"
#include "types/light.hxx"

namespace york::engine {
    class AtmosphereInstance;
    class CloudsInstance;
    class LightProbesInstance;
    class PostEffectInstance;
    class Instance;
    class SkyInstance;
    class World;

    // Unit vector toward a body on the sun's daily path, for a clock time
    // (hours), latitude (degrees) and day of the year. World axes: +Y up,
    // -Z north, +X east, so the sun rises in +X and, north of the tropics,
    // stands toward +Z (south) at noon.
    [[nodiscard]] glm::vec3 sunPathDirection(float clockHours, float latitudeDegrees, float dayOfYear);

    // Fraction of light from `directionToLight` that reaches the ground
    // through the air (Rayleigh, Mie and ozone; the same model as the sky
    // shader). Reddens and dims toward the horizon; zero below it.
    [[nodiscard]] glm::vec3 atmosphericTransmittance(glm::vec3 directionToLight, float rayleigh, float mie);

    // The World's Sky, Atmosphere and Clouds (the first of each), tracked
    // by events. update() runs the day clock and the cloud drift; apply()
    // turns them into a frame's sky settings and the sun or moon light.
    class Environment {
    public:
        // Least common multiple of the cloud noise tiles (clouds.frag).
        static constexpr float kCloudOffsetPeriod = 76800.0f;

        explicit Environment(World &world);
        ~Environment();
        Environment(const Environment &) = delete;
        Environment &operator=(const Environment &) = delete;

        void update(float deltaSeconds);
        // False (and nothing written) without a Sky. Otherwise fills `sky`
        // and puts the shadowed sun or moon light first in `lights`.
        bool apply(render::SkySettings &sky, std::vector<types::Light> &lights) const;
        // The first enabled post effect of each kind, over `post`.
        void applyPost(render::PostProcessSettings &post) const;

        [[nodiscard]] SkyInstance *sky() const noexcept { return skies_.empty() ? nullptr : skies_.front(); }

    private:
        void track(Instance &instance);
        void untrack(Instance &instance);

        World &world_;
        Event<Instance *, Instance *>::Connection added_;
        Event<Instance *, Instance *>::Connection removing_;
        std::vector<SkyInstance *> skies_;
        std::vector<AtmosphereInstance *> atmospheres_;
        std::vector<CloudsInstance *> clouds_;
        std::vector<LightProbesInstance *> probes_;
        std::vector<PostEffectInstance *> effects_;
        glm::vec2 cloudOffset_{0.0f};
        float time_{0.0f};
    };
}

#endif // YORK_ENGINE_ENVIRONMENT_HXX
