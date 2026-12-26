#ifndef YORK_ENGINE_PARTICLE_SYSTEM_HXX
#define YORK_ENGINE_PARTICLE_SYSTEM_HXX

#include <span>
#include <vector>

#include "engine/core/event.hxx"
#include "engine/particles/particle_emitter.hxx"

namespace york::engine {
    class World;
    namespace physics { class Simulation; }

    // Steps every ParticleEmitter in the World and lays out what is drawn.
    class ParticleSystem {
    public:
        // Drawn in all, nearest kept: a budget no scene of emitters goes past.
        static constexpr std::size_t kMaxDrawn = 12000;
        ParticleSystem(World &world, physics::Simulation &simulation);
        void update(float seconds);
        void build(glm::vec3 eye);
        [[nodiscard]] std::span<const render::ParticleSprite> sprites() const noexcept { return sprites_; }
        [[nodiscard]] std::span<const render::ParticleRibbonVertex> ribbons() const noexcept { return ribbons_; }

    private:
        World &world_;
        physics::Simulation &simulation_;
        std::vector<ParticleEmitter *> emitters_;
        std::vector<render::ParticleSprite> sprites_, sorted_;
        std::vector<render::ParticleRibbonVertex> ribbons_;
        std::vector<std::pair<float, std::uint32_t>> order_;
        Event<Instance *, Instance *>::Connection added_, removing_;
    };
}

#endif // YORK_ENGINE_PARTICLE_SYSTEM_HXX
