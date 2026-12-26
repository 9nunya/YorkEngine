#include "engine/particles/particle_system.hxx"

#include <algorithm>

#include "engine/core/world/world.hxx"
#include "engine/physics/simulation.hxx"

namespace york::engine {
    ParticleSystem::ParticleSystem(World &world, physics::Simulation &simulation) : world_{world}, simulation_{simulation} {
        const auto track = [this](Instance *instance) {
            if (auto *emitter = dynamic_cast<ParticleEmitter *>(instance); emitter != nullptr && std::ranges::find(emitters_, emitter) == emitters_.end())
                emitters_.push_back(emitter);
        };
        added_ = world_.DescendantAdded.connect([track](Instance *, Instance *descendant) { track(descendant); });
        removing_ = world_.DescendantRemoving.connect([this](Instance *, Instance *descendant) {
            if (auto *emitter = dynamic_cast<ParticleEmitter *>(descendant)) std::erase(emitters_, emitter);
        });
        for (Instance *descendant : world_.descendants()) track(descendant);
    }

    void ParticleSystem::update(const float seconds) {
        // A few hundred rays a frame between them; past that they fly through.
        int rays = 400;
        const ParticleEmitter::Ray ray = [&](const glm::vec3 from, const glm::vec3 to, glm::vec3 &normal) -> std::optional<glm::vec4> {
            const glm::vec3 way = to - from;
            const float length = glm::length(way);
            if (!(length > 1.0e-6f) || rays-- <= 0) return std::nullopt;
            physics::QueryFilter filter;
            filter.includeSensors = false;
            const auto hit = simulation_.rayCast(from, way / length, length, filter);
            if (!hit) return std::nullopt;
            normal = hit->normal;
            return glm::vec4{hit->point, 0.0f};
        };
        for (ParticleEmitter *emitter : emitters_)
            if (emitter->enabled() || !emitter->idle()) emitter->step(seconds, simulation_.gravity(), ray);
    }

    void ParticleSystem::build(const glm::vec3 eye) {
        sprites_.clear();
        ribbons_.clear();
        for (const ParticleEmitter *emitter : emitters_)
            if (!emitter->idle()) emitter->build(eye, sprites_, ribbons_);
        if (sprites_.empty()) return;
        // Furthest first: each covers those behind it.
        order_.clear();
        for (std::size_t i = 0; i < sprites_.size(); ++i) {
            const glm::vec3 away = glm::vec3{sprites_[i].position} - eye;
            order_.emplace_back(-glm::dot(away, away), static_cast<std::uint32_t>(i));
        }
        std::ranges::sort(order_);
        const std::size_t skip = order_.size() > kMaxDrawn ? order_.size() - kMaxDrawn : 0;
        sorted_.clear();
        for (std::size_t i = skip; i < order_.size(); ++i) sorted_.push_back(sprites_[order_[i].second]);
        sprites_.swap(sorted_);
    }
}
