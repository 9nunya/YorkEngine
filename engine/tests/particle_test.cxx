// Particles without a window: how many there are, where they go, that they end.
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <vector>

#include "engine/particles/particle_emitter.hxx"

namespace {
    using namespace york::engine;

    void check(const bool good, const char *what) { if (!good) throw std::runtime_error(what); }

    struct Drawn {
        std::vector<york::render::ParticleSprite> sprites;
        std::vector<york::render::ParticleRibbonVertex> ribbons;
    };
    Drawn draw(const ParticleEmitter &emitter) {
        Drawn drawn;
        emitter.build({0.0f, 1.0f, 5.0f}, drawn.sprites, drawn.ribbons);
        for (const auto &s : drawn.sprites)
            for (const glm::vec4 v : {s.position, s.stretch, s.color, s.look, s.light})
                check(std::isfinite(v.x + v.y + v.z + v.w), "what is drawn is finite");
        for (const auto &r : drawn.ribbons) check(std::isfinite(r.position.x + r.position.y + r.position.z), "ribbons are finite");
        check(drawn.ribbons.size() % 3 == 0, "ribbons are whole triangles");
        return drawn;
    }
    const glm::vec3 kGravity{0.0f, -9.81f, 0.0f};

    void burstThenGone() {
        ParticleEmitter emitter;
        ParticleLayer layer;
        layer.count = 40.0f, layer.life = 0.5f, layer.speed = 2.0f, layer.trail = 0.2f;
        emitter.setLayers({layer});
        emitter.burst({}, {}, 1.0f);
        emitter.step(1.0f / 60.0f, kGravity, {});
        check(emitter.particleCount() == 40, "a burst gives its Count");
        for (int i = 0; i < 6; ++i) emitter.step(1.0f / 60.0f, kGravity, {});
        const Drawn drawn = draw(emitter);
        check(drawn.sprites.size() == 40 && !drawn.ribbons.empty(), "all are drawn, with their trails");
        for (int i = 0; i < 90; ++i) emitter.step(1.0f / 60.0f, kGravity, {}), draw(emitter);
        check(emitter.idle(), "they end");
    }

    void rateAndBudget() {
        ParticleEmitter emitter;
        ParticleLayer layer;
        layer.rate = 100.0f, layer.life = 60.0f;
        emitter.setLayers({layer});
        emitter.setEnabled(true);
        for (int i = 0; i < 60; ++i) emitter.step(1.0f / 60.0f, kGravity, {});
        check(std::abs(static_cast<int>(emitter.particleCount()) - 100) <= 1, "Rate is a second's worth");
        layer.rate = 0.0f, layer.count = 1.0e6f;
        emitter.setLayers({layer});
        emitter.burst({}, {}, 1.0f);
        emitter.step(1.0f / 60.0f, kGravity, {});
        check(emitter.particleCount() == ParticleEmitter::kMaxParticles, "never more than the budget");
    }

    void bounces() {
        ParticleEmitter emitter;
        ParticleLayer layer;
        layer.count = 50.0f, layer.life = 5.0f, layer.gravity = 1.0f, layer.bounce = 0.5f;
        emitter.setLayers({layer});
        emitter.burst({.position = {0.0f, 1.0f, 0.0f}}, {}, 1.0f);
        const ParticleEmitter::Ray floor = [](const glm::vec3 from, const glm::vec3 to, glm::vec3 &normal) -> std::optional<glm::vec4> {
            if (from.y < 0.0f || to.y >= 0.0f) return std::nullopt;
            normal = {0.0f, 1.0f, 0.0f};
            return glm::vec4{glm::mix(from, to, from.y / (from.y - to.y)), 0.0f};
        };
        for (int i = 0; i < 180; ++i) {
            emitter.step(1.0f / 60.0f, kGravity, floor);
            for (const auto &sprite : draw(emitter).sprites) check(sprite.position.y > -0.001f, "none falls through the floor");
        }
    }

    void sweepsAndNames() {
        ParticleEmitter emitter;
        for (int i = 0; i < 8; ++i) {
            const float x = static_cast<float>(i) * 0.1f;
            emitter.sweep({x, 0.0f, 0.0f}, {x, 1.0f, 0.0f}, {1.0f, 1.0f, 1.0f}, 0.2f, 1.0f, i == 7);
            emitter.step(1.0f / 60.0f, kGravity, {});
        }
        check(!draw(emitter).ribbons.empty(), "a blade's sweep is a ribbon");
        for (int i = 0; i < 30; ++i) emitter.step(1.0f / 60.0f, kGravity, {});
        check(emitter.idle(), "and fades");
        ParticleLayer layer;
        check(layer.set("Size", 0.5f) && layer.size == 0.5f && layer.set("Kind", std::string_view{"Smoke"}), "fields by name");
        check(!layer.set("Sise", 0.5f), "a misspelt one is told");
        bool refused = false;
        try { layer.set("Size", std::nanf("")); } catch (const std::invalid_argument &) { refused = true; }
        check(refused, "not a number is refused");
    }
}

int main() {
    try {
        burstThenGone();
        rateAndBudget();
        bounces();
        sweepsAndNames();
    } catch (const std::exception &error) {
        std::cerr << "particle_test failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "particles: ok\n";
    return 0;
}
