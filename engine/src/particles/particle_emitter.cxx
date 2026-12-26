#include "engine/particles/particle_emitter.hxx"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <numbers>
#include <stdexcept>
#include <unordered_map>

namespace york::engine {
    namespace {
        constexpr float kPi = std::numbers::pi_v<float>;
        bool finite(const glm::vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
        void check(const bool good, const char *what) { if (!good) throw std::invalid_argument(what); }

        void across(const glm::vec3 axis, glm::vec3 &u, glm::vec3 &w) {
            u = glm::normalize(glm::cross(std::abs(axis.y) < 0.9f ? glm::vec3{0.0f, 1.0f, 0.0f} : glm::vec3{1.0f, 0.0f, 0.0f}, axis));
            w = glm::cross(axis, u);
        }

        // Air that swirls: a few sines out of step, without divergence to speak of.
        glm::vec3 swirl(const glm::vec3 p, const float t) {
            return {std::sin(p.y * 2.1f + t * 1.3f) + std::sin(p.z * 3.7f - t * 0.9f) * 0.6f,
                    std::sin(p.z * 1.9f - t * 1.1f) + std::sin(p.x * 3.3f + t * 0.7f) * 0.6f,
                    std::sin(p.x * 2.3f + t * 0.8f) + std::sin(p.y * 3.1f - t * 1.2f) * 0.6f};
        }

        const std::unordered_map<std::string_view, float ParticleLayer::*> kNumbers{
            {"Count", &ParticleLayer::count}, {"Rate", &ParticleLayer::rate}, {"Delay", &ParticleLayer::delay},
            {"Life", &ParticleLayer::life}, {"LifeSpread", &ParticleLayer::lifeSpread}, {"Radius", &ParticleLayer::radius},
            {"Ring", &ParticleLayer::ring}, {"Height", &ParticleLayer::height}, {"Speed", &ParticleLayer::speed},
            {"SpeedSpread", &ParticleLayer::speedSpread}, {"Spread", &ParticleLayer::spread}, {"Outward", &ParticleLayer::outward},
            {"Rise", &ParticleLayer::rise}, {"Inherit", &ParticleLayer::inherit}, {"Gravity", &ParticleLayer::gravity},
            {"Drag", &ParticleLayer::drag}, {"Turbulence", &ParticleLayer::turbulence}, {"TurbulenceScale", &ParticleLayer::turbulenceScale},
            {"Orbit", &ParticleLayer::orbit}, {"Pull", &ParticleLayer::pull}, {"Size", &ParticleLayer::size},
            {"SizeEnd", &ParticleLayer::sizeEnd}, {"SizeSpread", &ParticleLayer::sizeSpread}, {"Stretch", &ParticleLayer::stretch},
            {"Spin", &ParticleLayer::spin}, {"Alpha", &ParticleLayer::alpha}, {"AlphaEnd", &ParticleLayer::alphaEnd},
            {"FadeIn", &ParticleLayer::fadeIn}, {"Glow", &ParticleLayer::glow}, {"Additive", &ParticleLayer::additive},
            {"Lit", &ParticleLayer::lit}, {"Softness", &ParticleLayer::softness}, {"Bounce", &ParticleLayer::bounce},
            {"Trail", &ParticleLayer::trail}, {"TrailWidth", &ParticleLayer::trailWidth}, {"TrailKind", &ParticleLayer::trailKind},
        };
        constexpr std::array<std::string_view, 12> kKinds{"Soft", "Smoke", "Dust", "Spark", "Droplet", "Mist",
                                                          "Chip", "Leaf", "Flame", "Ring", "Flash", "Star"};
        std::atomic<std::uint32_t> nextSeed{0x2545f491u};
    }

    bool ParticleLayer::set(const std::string_view name, const float value) {
        check(std::isfinite(value), "a particle layer's numbers must be finite");
        if (name == "Dies") return dies = value != 0.0f, true;
        if (name == "Attached") return attached = value != 0.0f, true;
        const auto found = kNumbers.find(name);
        if (found == kNumbers.end()) return false;
        this->*found->second = value;
        return true;
    }

    bool ParticleLayer::set(const std::string_view name, const glm::vec3 value) {
        check(finite(value), "a particle layer's colours must be finite");
        if (name == "Color") return color = value, true;
        if (name == "ColorEnd") return colorEnd = value, true;
        return false;
    }

    bool ParticleLayer::set(const std::string_view name, const std::string_view value) {
        if (name != "Kind") return false;
        const auto found = std::ranges::find(kKinds, value);
        check(found != kKinds.end(), "no such particle Kind");
        kind = static_cast<Kind>(found - kKinds.begin());
        return true;
    }

    ParticleEmitter::ParticleEmitter(std::string name)
        : Instance{{}, InstanceType::Nothing, std::move(name)}, seed_{nextSeed.fetch_add(0x9e3779b9u) | 1u} {}

    float ParticleEmitter::random() {
        seed_ ^= seed_ << 13;
        seed_ ^= seed_ >> 17;
        seed_ ^= seed_ << 5;
        return static_cast<float>(seed_ & 0xFFFFFFu) / static_cast<float>(0xFFFFFF);
    }

    void ParticleEmitter::setFrame(const PFrame &frame) {
        check(finite(frame.position), "PFrame must be finite");
        frame_ = frame;
    }
    void ParticleEmitter::setScale(const float value) {
        check(std::isfinite(value) && value > 0.0f, "Scale must be above 0");
        scale_ = value;
    }
    void ParticleEmitter::setSpeed(const float value) {
        check(std::isfinite(value) && value >= 0.0f, "Speed must be 0 or more");
        timeScale_ = value;
    }
    void ParticleEmitter::setTint(const glm::vec3 value) {
        check(finite(value), "Tint must be finite");
        tint_ = value;
    }

    void ParticleEmitter::setLayers(std::vector<ParticleLayer> layers) {
        check(layers.size() <= kMaxLayers, "too many particle layers");
        clear();
        layers_ = std::move(layers);
        for (ParticleLayer &layer : layers_) layer.life = std::clamp(layer.life, 0.01f, 60.0f);
        owed_.assign(layers_.size(), 0.0f);
    }

    void ParticleEmitter::clear() {
        particles_.clear();
        trails_.clear();
        freeTrails_.clear();
        pending_.clear();
        sweeps_.clear();
    }

    void ParticleEmitter::burst(const PFrame &at, const glm::vec3 velocity, const float amount) {
        check(finite(at.position) && finite(velocity) && std::isfinite(amount) && amount >= 0.0f, "Burst needs finite values");
        for (std::size_t i = 0; i < layers_.size(); ++i)
            if (layers_[i].count > 0.0f) pending_.push_back({static_cast<std::uint16_t>(i), layers_[i].delay, layers_[i].count * amount, at, velocity});
    }

    void ParticleEmitter::sweep(const glm::vec3 root, const glm::vec3 tip, const glm::vec3 color, const float life, const float glow, const bool last) {
        check(finite(root) && finite(tip) && finite(color) && std::isfinite(life) && std::isfinite(glow), "Sweep needs finite values");
        if (sweeps_.empty() || !sweeps_.back().open) sweeps_.push_back({{}, color, std::clamp(life, 0.02f, 5.0f), std::max(glow, 0.0f), random(), true});
        Sweep &sweep = sweeps_.back();
        if (sweep.edges.size() < 512) sweep.edges.push_back({root, tip, 0.0f});
        sweep.open = !last;
    }

    void ParticleEmitter::spawn(const std::uint16_t index, const PFrame &at, const glm::vec3 velocity, const float ahead) {
        if (particles_.size() >= kMaxParticles) return;
        const ParticleLayer &layer = layers_[index];
        const glm::vec3 forward = at.rotation * glm::vec3{0.0f, 0.0f, -1.0f}, up = at.rotation * glm::vec3{0.0f, 1.0f, 0.0f};
        glm::vec3 u, w;
        across(forward, u, w);
        Particle particle;
        particle.layer = index;
        particle.life = std::max(layer.life * spreadOf(layer.lifeSpread), 0.01f);
        particle.size = std::max(spreadOf(layer.sizeSpread), 0.05f);
        particle.seed = random();
        particle.turn = random() * 2.0f * kPi;
        particle.spin = layer.spin * (2.0f * random() - 1.0f);
        glm::vec3 off{0.0f};
        if (layer.radius > 0.0f) {
            const float z = 2.0f * random() - 1.0f, a = random() * 2.0f * kPi, flat = std::sqrt(1.0f - z * z);
            off += glm::vec3{flat * std::cos(a), z, flat * std::sin(a)} * (layer.radius * std::cbrt(random()));
        }
        glm::vec3 su, sw;
        across(up, su, sw);
        if (layer.ring > 0.0f) {
            const float a = random() * 2.0f * kPi;
            off += (su * std::cos(a) + sw * std::sin(a)) * layer.ring;
        }
        off += up * (layer.height * random());
        off *= scale_;
        const float angle = layer.spread * std::sqrt(random()), turn = random() * 2.0f * kPi;
        const glm::vec3 way = forward * std::cos(angle) + (u * std::cos(turn) + w * std::sin(turn)) * std::sin(angle);
        const glm::vec3 out = glm::dot(off, off) > 1.0e-10f ? glm::normalize(off) : way;
        particle.velocity = (way * (layer.speed * spreadOf(layer.speedSpread)) + out * layer.outward + up * layer.rise) * scale_ +
                            velocity * layer.inherit;
        particle.position = (layer.attached ? glm::vec3{0.0f} : at.position) + off + particle.velocity * ahead;
        if (layer.attached) particle.velocity -= velocity * layer.inherit;
        particle.age = ahead;
        if (layer.trail > 0.0f) {
            if (freeTrails_.empty()) {
                particle.trail = static_cast<std::uint32_t>(trails_.size());
                trails_.emplace_back();
            } else {
                particle.trail = freeTrails_.back();
                freeTrails_.pop_back();
            }
        }
        particles_.push_back(particle);
    }

    void ParticleEmitter::step(float seconds, const glm::vec3 gravity, const Ray &ray) {
        seconds = std::min(seconds * timeScale_, 0.1f);
        if (!(seconds > 0.0f)) return;
        clock_ += seconds;
        moving_ = placed_ ? (frame_.position - lastPosition_) / seconds : glm::vec3{0.0f};
        if (glm::length(moving_) > 60.0f) moving_ = glm::vec3{0.0f}; // put somewhere else, not moved
        const auto time = static_cast<float>(std::fmod(clock_, 1000.0));

        std::size_t kept = 0;
        for (std::size_t i = 0; i < particles_.size(); ++i) {
            Particle particle = particles_[i];
            const ParticleLayer &layer = layers_[particle.layer];
            particle.age += seconds;
            const bool trailing = layer.trail > 0.0f;
            bool over = particle.age >= particle.life;
            if (!over) {
                const glm::vec3 middle = layer.attached ? glm::vec3{0.0f} : frame_.position;
                glm::vec3 pull = gravity * layer.gravity;
                if (layer.turbulence > 0.0f)
                    pull += swirl(particle.position / std::max(layer.turbulenceScale * scale_, 1.0e-3f) + particle.seed * 3.0f, time) * layer.turbulence;
                if (layer.pull != 0.0f) pull += (middle - particle.position) * layer.pull;
                particle.velocity = (particle.velocity + pull * seconds) / (1.0f + layer.drag * seconds);
                glm::vec3 to = particle.position + particle.velocity * seconds;
                if (layer.orbit != 0.0f) {
                    const glm::vec3 up = frame_.rotation * glm::vec3{0.0f, 1.0f, 0.0f};
                    const glm::quat round = glm::angleAxis(layer.orbit * seconds, up);
                    to = middle + round * (to - middle);
                    particle.velocity = round * particle.velocity;
                }
                if (layer.bounce >= 0.0f || layer.dies) {
                    glm::vec3 normal{0.0f};
                    const glm::vec3 base = layer.attached ? frame_.position : glm::vec3{0.0f};
                    if (const auto hit = ray ? ray(base + particle.position, base + to, normal) : std::nullopt) {
                        over = layer.dies;
                        to = glm::vec3{*hit} - base + normal * 0.002f;
                        const float into = glm::dot(particle.velocity, normal);
                        particle.velocity = (particle.velocity - normal * into) * 0.7f - normal * (into * std::max(layer.bounce, 0.0f));
                        particle.spin *= 0.5f;
                    }
                }
                particle.position = to;
                particle.turn += particle.spin * seconds;
            }
            if (over) {
                if (trailing) freeTrails_.push_back(particle.trail);
                continue;
            }
            if (trailing) {
                Trail &trail = trails_[particle.trail];
                const float gap = layer.trail / static_cast<float>(kTrailPoints - 1);
                for (std::size_t k = 0; k < particle.trailCount; ++k) trail[k].w += seconds;
                // The newest stays at the particle; one is left behind every gap.
                if (particle.trailCount < 2 || trail[1].w >= gap) {
                    const std::size_t count = std::min<std::size_t>(particle.trailCount + 1u, kTrailPoints);
                    for (std::size_t k = count - 1; k > 0; --k) trail[k] = trail[k - 1];
                    particle.trailCount = static_cast<std::uint16_t>(count);
                }
                trail[0] = glm::vec4{particle.position, 0.0f};
            }
            particles_[kept++] = particle;
        }
        particles_.resize(kept);

        for (std::size_t i = 0; enabled_ && i < layers_.size(); ++i) {
            if (!(layers_[i].rate > 0.0f)) continue;
            owed_[i] = std::min(owed_[i] + layers_[i].rate * seconds, 512.0f);
            const int count = static_cast<int>(owed_[i]);
            owed_[i] -= static_cast<float>(count);
            for (int k = 0; k < count; ++k) {
                // Along the way it came this frame, not in a clump where it is.
                const float back = seconds * random();
                PFrame at = frame_;
                if (!layers_[i].attached) at.position -= moving_ * back;
                spawn(static_cast<std::uint16_t>(i), at, moving_, back);
            }
        }
        std::erase_if(pending_, [&](Pending &pending) {
            pending.wait -= seconds;
            if (pending.wait > 0.0f) return false;
            const float whole = std::floor(pending.count);
            const int count = static_cast<int>(whole) + (random() < pending.count - whole ? 1 : 0);
            for (int k = 0; k < count; ++k) spawn(pending.layer, pending.at, pending.velocity, 0.0f);
            return true;
        });
        for (Sweep &sweep : sweeps_) {
            for (Edge &edge : sweep.edges) edge.age += seconds;
            std::erase_if(sweep.edges, [&](const Edge &edge) { return edge.age >= sweep.life; });
        }
        std::erase_if(sweeps_, [](const Sweep &sweep) { return sweep.edges.empty(); });
        lastPosition_ = frame_.position;
        placed_ = true;
    }

    void ParticleEmitter::build(const glm::vec3 eye, std::vector<render::ParticleSprite> &sprites,
                                std::vector<render::ParticleRibbonVertex> &ribbons) const {
        for (const Particle &particle : particles_) {
            const ParticleLayer &layer = layers_[particle.layer];
            const float t = std::clamp(particle.age / particle.life, 0.0f, 1.0f);
            const float in = layer.fadeIn > 0.0f ? std::min(t / layer.fadeIn, 1.0f) : 1.0f;
            const glm::vec3 base = layer.attached ? frame_.position : glm::vec3{0.0f};
            const glm::vec4 color{glm::max(glm::mix(layer.color, layer.colorEnd, t) * tint_, glm::vec3{0.0f}),
                                  std::clamp(glm::mix(layer.alpha, layer.alphaEnd, t) * in, 0.0f, 1.0f)};
            const float size = std::max(glm::mix(layer.size, layer.sizeEnd, t) * particle.size * scale_, 0.0f);
            const glm::vec4 light{layer.lit, layer.glow, layer.softness * scale_, 0.0f};
            if (size > 0.0f && color.w > 0.0f)
                sprites.push_back({glm::vec4{base + particle.position, size}, glm::vec4{particle.velocity * layer.stretch, particle.turn}, color,
                                   glm::vec4{static_cast<float>(layer.kind), particle.seed, t, layer.additive}, light});
            if (layer.trail > 0.0f && particle.trailCount > 1) {
                const Trail &trail = trails_[particle.trail];
                std::array<render::ParticleRibbonVertex, 2> before;
                for (std::size_t k = 0; k < particle.trailCount; ++k) {
                    const glm::vec3 at = base + glm::vec3{trail[k]};
                    const glm::vec3 along = glm::vec3{trail[k > 0 ? k - 1 : 0]} - glm::vec3{trail[std::min<std::size_t>(k + 1, particle.trailCount - 1u)]};
                    const glm::vec3 side = glm::cross(along, eye - at);
                    const float length = glm::length(side);
                    const float old = std::clamp(trail[k].w / layer.trail, 0.0f, 1.0f);
                    const glm::vec3 half = length > 1.0e-9f ? side / length * (layer.trailWidth * scale_ * particle.size * (1.0f - 0.6f * old)) : glm::vec3{0.0f};
                    const glm::vec4 look{layer.trailKind, particle.seed, old, layer.additive};
                    const std::array<render::ParticleRibbonVertex, 2> now{{{glm::vec4{at - half, -1.0f}, color, look, light}, {glm::vec4{at + half, 1.0f}, color, look, light}}};
                    if (k > 0) ribbons.insert(ribbons.end(), {before[0], before[1], now[1], before[0], now[1], now[0]});
                    before = now;
                }
            }
        }
        for (const Sweep &sweep : sweeps_) {
            if (sweep.edges.size() < 2) continue;
            // Between two frames the blade went round, not straight: a curve through its edges.
            const auto at = [&](const std::ptrdiff_t i) -> const Edge & {
                return sweep.edges[static_cast<std::size_t>(std::clamp<std::ptrdiff_t>(i, 0, static_cast<std::ptrdiff_t>(sweep.edges.size()) - 1))];
            };
            const auto curve = [](const glm::vec3 a, const glm::vec3 b, const glm::vec3 c, const glm::vec3 d, const float t) {
                return 0.5f * (2.0f * b + (c - a) * t + (2.0f * a - 5.0f * b + 4.0f * c - d) * t * t + (3.0f * b - a - 3.0f * c + d) * t * t * t);
            };
            std::array<render::ParticleRibbonVertex, 2> before;
            bool first = true;
            for (std::ptrdiff_t i = 0; i + 1 < static_cast<std::ptrdiff_t>(sweep.edges.size()); ++i)
                for (int part = 0; part < 6; ++part) {
                    const float t = static_cast<float>(part) / 5.0f;
                    const Edge &a = at(i - 1), &b = at(i), &c = at(i + 1), &d = at(i + 2);
                    const glm::vec4 look{1.0f, sweep.seed, std::clamp(glm::mix(b.age, c.age, t) / sweep.life, 0.0f, 1.0f), 0.6f};
                    const glm::vec4 color{sweep.color * tint_, 0.85f}, light{sweep.glow > 0.0f ? 0.0f : 1.0f, sweep.glow, 0.0f, 0.0f};
                    const std::array<render::ParticleRibbonVertex, 2> now{{
                        {glm::vec4{curve(a.root, b.root, c.root, d.root, t), -1.0f}, color, look, light},
                        {glm::vec4{curve(a.tip, b.tip, c.tip, d.tip, t), 1.0f}, color, look, light}}};
                    if (!first) ribbons.insert(ribbons.end(), {before[0], before[1], now[1], before[0], now[1], now[0]});
                    before = now;
                    first = false;
                }
        }
    }
}
