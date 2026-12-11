#include "engine/fluid/fluid_stains.hxx"

#include <algorithm>
#include <cmath>
#include <limits>

namespace york::engine::fluid {
    namespace {
        constexpr float kPi = 3.14159265358979323846f;
        // A wall holds a film this wide (m) before the excess runs down it.
        constexpr float kWallHoldRadius = 0.018f;
        // Longest a run gets (m).
        constexpr float kMaxRun = 1.5f;

        std::uint32_t nextSeed(std::uint32_t &state) {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            return state;
        }

        // Straight down the surface, or none on a floor or ceiling.
        glm::vec3 downOn(const glm::vec3 normal) {
            const glm::vec3 down = glm::vec3{0.0f, -1.0f, 0.0f} - normal * -normal.y;
            const float length = glm::length(down);
            return length > 1e-3f ? down / length : glm::vec3{0.0f};
        }

        // Any unit direction in the surface (a floor's default "along").
        glm::vec3 inSurface(const glm::vec3 normal) {
            const glm::vec3 helper = std::abs(normal.z) < 0.9f ? glm::vec3{0.0f, 0.0f, 1.0f} : glm::vec3{1.0f, 0.0f, 0.0f};
            return glm::normalize(helper - normal * glm::dot(helper, normal));
        }
    }

    void StainField::setSettings(const StainSettings &settings) {
        settings_ = settings;
        settings_.filmThickness = std::max(settings_.filmThickness, 1e-5f);
        settings_.spreadTime = std::max(settings_.spreadTime, 0.01f);
        settings_.residue = std::clamp(settings_.residue, 0.0f, 1.0f);
        while (stains_.size() > settings_.maxStains) evictLeast();
        for (Stain &stain : stains_) stain.target = targetRadius(stain);
    }

    void StainField::removeBody(const std::uint64_t body) {
        if (body == 0) return;
        std::erase_if(stains_, [body](const Stain &stain) { return stain.body == body; });
    }

    void StainField::evictLeast() {
        if (stains_.empty()) return;
        // The least of them goes: the smallest, driest, longest untouched
        // (never a pool still being fed). Order does not matter to drawing.
        std::size_t least = 0;
        float lowest = std::numeric_limits<float>::max();
        for (std::size_t i = 0; i < stains_.size(); ++i) {
            const Stain &stain = stains_[i];
            const float worth = stain.volume * (1.0f - 0.5f * dryness(stain)) / (1.0f + stain.age * 0.05f);
            if (worth < lowest) {
                lowest = worth;
                least = i;
            }
        }
        stains_[least] = stains_.back();
        stains_.pop_back();
    }

    float StainField::depthFor(const float volume) const noexcept {
        // About 20 ml to stand halfway to a deep puddle's depth.
        constexpr float kPoolVolume = 2.0e-5f;
        return settings_.filmThickness * (1.0f + (kPoolDepth - 1.0f) * (1.0f - std::exp(-std::max(volume, 0.0f) / kPoolVolume)));
    }

    float StainField::areaFor(const float volume) const noexcept {
        return std::max(volume, 0.0f) / depthFor(volume);
    }

    float StainField::dryness(const Stain &stain) const noexcept {
        if (settings_.dryTime <= 0.0f) return 0.0f;
        return std::clamp(stain.age / settings_.dryTime, 0.0f, 1.0f);
    }

    float StainField::thickness(const Stain &stain) const noexcept {
        // Drying leaves the solids: a thinner film over the same area (an
        // evaporating liquid also shrinks, in targetRadius).
        return depthFor(stain.wall ? std::min(stain.volume, wallHold(stain)) : stain.volume) * (1.0f - 0.6f * dryness(stain));
    }

    float StainField::runWidth(const Stain &stain) noexcept {
        return std::clamp(stain.radius * 0.3f, 0.003f, 0.012f);
    }

    float StainField::wallHold(const Stain &stain) const noexcept {
        // Not every patch of wall holds the same (its texture, how the drop
        // struck): from half to one and a half times as much, by the stain.
        const float vary = 0.5f + static_cast<float>(stain.seed % 1024u) / 1023.0f;
        return settings_.filmThickness * kPi * kWallHoldRadius * kWallHoldRadius * vary;
    }

    float StainField::targetRadius(const Stain &stain) const noexcept {
        // What is left of an evaporating liquid covers less.
        float volume = stain.volume * (1.0f - (1.0f - settings_.residue) * dryness(stain));
        // A wall keeps only what it holds round the landing; the rest is in the run.
        if (stain.wall) volume = std::min(volume, wallHold(stain) * 1.5f);
        return std::sqrt(areaFor(volume) / (kPi * stain.elongation));
    }

    void StainField::deposit(const glm::vec3 position, const glm::vec3 normal, const glm::vec3 velocity,
                             const float volume, const std::uint64_t body) {
        if (volume <= 0.0f || settings_.maxStains == 0) return;
        const float nl = glm::length(normal);
        if (!(nl > 1e-4f) || !std::isfinite(position.x + position.y + position.z)) return;
        const glm::vec3 n = normal / nl;
        const glm::vec3 v = std::isfinite(velocity.x + velocity.y + velocity.z) ? velocity : glm::vec3{0.0f};
        const float into = std::max(0.0f, -glm::dot(v, n));
        const glm::vec3 slide = v - n * glm::dot(v, n);
        const float sliding = glm::length(slide);
        const bool wall = std::abs(n.y) < 0.7f;
        const bool splashing = into > settings_.splashSpeed;
        const float ownRadius = std::sqrt(areaFor(volume) / kPi);

        // Join the stain it lands in (newest first: it is usually the one
        // just made by the same burst). A hard splat only joins one it lands
        // well inside; it otherwise makes its own mark beside it.
        Stain *nearest = nullptr;
        float nearestDistance = 0.0f;
        for (auto it = stains_.rbegin(); it != stains_.rend(); ++it) {
            Stain &stain = *it;
            if (stain.body != body || glm::dot(stain.normal, n) < 0.9f) continue;
            const glm::vec3 offset = position - stain.position;
            if (std::abs(glm::dot(offset, n)) > 0.02f) continue;
            const glm::vec3 across = offset - n * glm::dot(offset, n);
            const float distance = glm::length(across);
            // Where it is spreading to, not only where it has got: a stream
            // of drops lands in the pool the first ones are making.
            const float reach = std::max(stain.radius, stain.target * 0.8f) * (1.0f + (stain.elongation - 1.0f) * 0.5f);
            bool joins = splashing ? distance < reach * 0.9f : distance < reach + ownRadius * 0.5f;
            // Running down a wall: what lands on the run feeds it.
            if (!joins && stain.wall && stain.runLength > 0.0f) {
                const glm::vec3 down = downOn(stain.normal);
                const float below = glm::dot(offset, down);
                const float side = glm::length(across - down * below);
                joins = !splashing && below > 0.0f && below < stain.runLength && side < runWidth(stain) * 3.0f;
            }
            if (joins) {
                const float share = volume / (stain.volume + volume);
                stain.position += across * (share * 0.5f);
                stain.volume += volume;
                stain.elongation = 1.0f + (stain.elongation - 1.0f) * (1.0f - share);
                stain.age *= 1.0f - share;
                stain.target = targetRadius(stain);
                return;
            }
            if (!nearest || distance < nearestDistance) {
                nearest = &stain;
                nearestDistance = distance;
            }
        }
        // Full: rather than lose an old stain, a landing near one joins it.
        if (stains_.size() >= settings_.maxStains) {
            if (nearest && nearestDistance < nearest->radius * 3.0f + ownRadius) {
                nearest->volume += volume;
                nearest->age *= 0.5f;
                nearest->target = targetRadius(*nearest);
                return;
            }
            evictLeast();
        }

        Stain stain;
        stain.position = position;
        stain.normal = n;
        stain.wall = wall;
        stain.body = body;
        stain.volume = volume;
        stain.seed = nextSeed(seed_);
        // A drop striking at a slant leaves an ellipse as long as
        // 1 / sin(angle of impact) times its width (bloodstain analysis).
        if (sliding > 0.15f) {
            stain.along = slide / sliding;
            const float sine = into / std::max(std::sqrt(into * into + sliding * sliding), 1e-4f);
            stain.elongation = std::clamp(1.0f / std::max(sine, 0.25f), 1.0f, 4.0f);
        } else {
            const glm::vec3 down = downOn(n);
            stain.along = glm::dot(down, down) > 0.5f ? down : inSurface(n);
            stain.elongation = 1.0f;
        }
        const float speed = std::sqrt(into * into + sliding * sliding);
        stain.splash = std::clamp((speed - settings_.splashSpeed * 0.5f) / (settings_.splashSpeed * 2.0f), 0.0f, 1.0f);
        // It lands the size of the drop and spreads from there.
        stain.radius = ownRadius * 0.35f;
        stain.target = targetRadius(stain);
        stains_.push_back(stain);
    }

    void StainField::step(const float seconds) {
        if (seconds <= 0.0f || stains_.empty()) return;
        const float spread = 1.0f - std::exp(-seconds / settings_.spreadTime);
        std::size_t kept = 0;
        for (std::size_t i = 0; i < stains_.size(); ++i) {
            Stain stain = stains_[i];
            stain.age += seconds;
            const float dry = dryness(stain);
            if (settings_.dryTime > 0.0f && settings_.residue < 0.01f && dry >= 1.0f) continue;
            const float target = stain.target = targetRadius(stain);
            // Spreads at the liquid's pace; shrinks (evaporating) slower.
            stain.radius += (target - stain.radius) * (target > stain.radius ? spread : spread * 0.25f);
            if (stain.wall) {
                // More than the wall holds runs down it, slowing as the run
                // has taken what there was and as it dries.
                const float excess = stain.volume - wallHold(stain);
                if (excess > 0.0f && dry < 0.5f) {
                    const float reach = std::min(kMaxRun, excess / (runWidth(stain) * settings_.filmThickness * 1.6f));
                    if (stain.runLength < reach) {
                        const float slow = std::clamp(1.0f - stain.runLength / reach, 0.15f, 1.0f);
                        stain.runLength = std::min(reach, stain.runLength + settings_.runSpeed * slow * (1.0f - dry * 2.0f) * seconds);
                    }
                }
            }
            stains_[kept++] = stain;
        }
        stains_.resize(kept);
    }
}
