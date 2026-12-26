#ifndef YORK_ENGINE_PARTICLE_EMITTER_HXX
#define YORK_ENGINE_PARTICLE_EMITTER_HXX

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <glm/glm.hpp>

#include "engine/core/instance.hxx"
#include "engine/math/pframe.hxx"
#include "render/render_frame.hxx"

namespace york::engine {
    // One kind of particle of an effect: how it leaves, moves and looks.
    // "End" values are reached at the end of a particle's life.
    struct ParticleLayer {
        // How it looks (particle.frag draws these).
        enum class Kind : int { Soft, Smoke, Dust, Spark, Droplet, Mist, Chip, Leaf, Flame, Ring, Flash, Star };
        Kind kind{Kind::Soft};
        // How many: `count` at each Burst, `rate` a second while Enabled.
        float count{0.0f}, rate{0.0f}, delay{0.0f};
        float life{1.0f}, lifeSpread{0.3f};  // s; spread is a share of it, either way
        // Where they start: in a ball, or on a ring or a line up, about the emitter.
        float radius{0.0f}, ring{0.0f}, height{0.0f};
        // The way they leave: `speed` m/s within `spread` radians of the
        // emitter's forward (-Z); `outward` m/s away from its middle and `rise` up.
        float speed{0.0f}, speedSpread{0.4f}, spread{0.3f}, outward{0.0f}, rise{0.0f}, inherit{1.0f};
        float gravity{0.0f}; // times the World's
        float drag{0.0f};    // 1/s
        float turbulence{0.0f}, turbulenceScale{0.4f}; // m/s^2, m
        float orbit{0.0f};   // radians/s round the emitter's up axis
        float pull{0.0f};    // 1/s^2 toward the emitter's middle
        float size{0.05f}, sizeEnd{0.05f}, sizeSpread{0.3f}; // m, radius
        float stretch{0.0f}; // s of its own travel it is drawn out by
        float spin{0.0f};    // radians/s, either way
        glm::vec3 color{1.0f}, colorEnd{1.0f};
        float alpha{1.0f}, alphaEnd{0.0f}, fadeIn{0.0f}; // fadeIn a share of its life
        float glow{0.0f};    // 0 lit by the scene, else how bright it is by itself
        float additive{0.0f};
        float lit{1.0f};
        float softness{0.05f}; // m over which it fades into a surface
        float bounce{-1.0f}; // 0..1 off what it hits; below 0 it passes through
        bool dies{false};    // where it hits
        bool attached{false}; // moves with the emitter
        float trail{0.0f}, trailWidth{0.01f}; // s of ribbon behind it, m half wide
        float trailKind{0.0f}; // 0 soft, 1 blade, 2 wisp

        // By name, as a script gives them. False: no such field.
        bool set(std::string_view name, float value);
        bool set(std::string_view name, glm::vec3 value);
        bool set(std::string_view name, std::string_view value);
    };

    // Gives off particles: an effect of one or more layers, thrown out at
    // once (Burst) or kept going (Enabled). Drawn over the scene, lit by it
    // unless they glow. Follows a joint of a skinned MeshPart when attached.
    class ParticleEmitter final : public Instance {
    public:
        static constexpr std::size_t kMaxParticles = 4096; // of one emitter
        static constexpr std::size_t kMaxLayers = 16;
        using Ray = std::function<std::optional<glm::vec4>(glm::vec3 from, glm::vec3 to, glm::vec3 &normal)>;

        explicit ParticleEmitter(std::string name = "ParticleEmitter");

        [[nodiscard]] bool enabled() const noexcept { return enabled_; }
        void setEnabled(bool value) { enabled_ = value; }
        [[nodiscard]] const PFrame &frame() const noexcept { return frame_; }
        void setFrame(const PFrame &frame);
        [[nodiscard]] float scale() const noexcept { return scale_; }
        void setScale(float value);
        [[nodiscard]] float speed() const noexcept { return timeScale_; }
        void setSpeed(float value);
        [[nodiscard]] glm::vec3 tint() const noexcept { return tint_; }
        void setTint(glm::vec3 value);

        void setLayers(std::vector<ParticleLayer> layers);
        // Every layer's `count`, times `amount`, from `at`, carried along at `velocity`.
        void burst(const PFrame &at, glm::vec3 velocity, float amount);
        // A blade's edge now, its root and its tip: joined to the last one as a
        // ribbon that fades over `life` seconds. `last` ends the sweep.
        void sweep(glm::vec3 root, glm::vec3 tip, glm::vec3 color, float life, float glow, bool last);
        void clear();
        [[nodiscard]] std::size_t particleCount() const noexcept { return particles_.size(); }
        [[nodiscard]] bool idle() const noexcept { return particles_.empty() && pending_.empty() && sweeps_.empty(); }

        void step(float seconds, glm::vec3 gravity, const Ray &ray);
        void build(glm::vec3 eye, std::vector<render::ParticleSprite> &sprites, std::vector<render::ParticleRibbonVertex> &ribbons) const;

    private:
        struct Particle {
            glm::vec3 position{0.0f}, velocity{0.0f};
            float age{0.0f}, life{1.0f}, size{1.0f}, turn{0.0f}, spin{0.0f}, seed{0.0f};
            std::uint16_t layer{0};
            std::uint16_t trailCount{0};
            std::uint32_t trail{0}; // its row in trails_
        };
        struct Pending { std::uint16_t layer{0}; float wait{0.0f}, count{0.0f}; PFrame at; glm::vec3 velocity{0.0f}; };
        struct Edge { glm::vec3 root{0.0f}, tip{0.0f}; float age{0.0f}; };
        struct Sweep { std::vector<Edge> edges; glm::vec3 color{1.0f}; float life{0.2f}, glow{1.0f}, seed{0.0f}; bool open{true}; };
        static constexpr std::size_t kTrailPoints = 14;
        using Trail = std::array<glm::vec4, kTrailPoints>; // xyz, w age

        void spawn(std::uint16_t layer, const PFrame &at, glm::vec3 velocity, float ahead);
        [[nodiscard]] float random();
        [[nodiscard]] float spreadOf(float share) { return 1.0f + share * (2.0f * random() - 1.0f); }

        std::vector<ParticleLayer> layers_;
        std::vector<float> owed_;
        std::vector<Particle> particles_;
        std::vector<Trail> trails_;
        std::vector<std::uint32_t> freeTrails_;
        std::vector<Pending> pending_;
        std::vector<Sweep> sweeps_;
        PFrame frame_{};
        glm::vec3 lastPosition_{0.0f}, moving_{0.0f};
        bool placed_{false};
        glm::vec3 tint_{1.0f};
        float scale_{1.0f}, timeScale_{1.0f};
        bool enabled_{false};
        double clock_{0.0};
        std::uint32_t seed_{0};
    };
}

#endif // YORK_ENGINE_PARTICLE_EMITTER_HXX
