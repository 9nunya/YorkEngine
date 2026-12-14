#include "engine/fluid/fluid_wall_runs.hxx"

#include <algorithm>
#include <cmath>
#include <limits>

namespace york::engine::fluid {
    namespace {
        constexpr float kPi = 3.14159265358979323846f;
        // A wall holds a film this wide (m) round a landing before the excess runs.
        constexpr float kWallHoldRadius = 0.018f;
        // Longest a run gets with no floor under it (m).
        constexpr float kMaxRun = 1.5f;

        std::uint32_t nextSeed(std::uint32_t &state) {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            return state;
        }

        // Straight down the surface.
        glm::vec3 downOn(const glm::vec3 normal) {
            const glm::vec3 down = glm::vec3{0.0f, -1.0f, 0.0f} - normal * -normal.y;
            const float length = glm::length(down);
            return length > 1e-3f ? down / length : glm::vec3{0.0f, -1.0f, 0.0f};
        }
    }

    void WallRuns::setSettings(const WallRunSettings &settings) {
        settings_ = settings;
        settings_.filmThickness = std::max(settings_.filmThickness, 1e-5f);
        settings_.spreadTime = std::max(settings_.spreadTime, 0.01f);
        settings_.residue = std::clamp(settings_.residue, 0.0f, 1.0f);
        while (runs_.size() > settings_.maxRuns) evictLeast();
        for (WallRun &run : runs_) run.target = targetRadius(run);
    }

    void WallRuns::removeBody(const std::uint64_t body) {
        if (body == 0) return;
        std::erase_if(runs_, [body](const WallRun &run) { return run.body == body; });
    }

    void WallRuns::evictLeast() {
        if (runs_.empty()) return;
        // The least goes: the smallest, driest, longest untouched.
        std::size_t least = 0;
        float lowest = std::numeric_limits<float>::max();
        for (std::size_t i = 0; i < runs_.size(); ++i) {
            const WallRun &run = runs_[i];
            const float worth = run.volume * (1.0f - 0.5f * dryness(run)) / (1.0f + run.age * 0.05f);
            if (worth < lowest) {
                lowest = worth;
                least = i;
            }
        }
        if (dryness(runs_[least]) < 1.0f) evaporated_ += runs_[least].volume;
        runs_[least] = runs_.back();
        runs_.pop_back();
    }

    double WallRuns::liquidVolume() const noexcept {
        double total = 0.0;
        for (const WallRun &run : runs_)
            if (dryness(run) < 1.0f) total += run.volume;
        return total;
    }

    float WallRuns::dryness(const WallRun &run) const noexcept {
        if (settings_.dryTime <= 0.0f) return 0.0f;
        return std::clamp(run.age / settings_.dryTime, 0.0f, 1.0f);
    }

    float WallRuns::thickness(const WallRun &run) const noexcept {
        // Drying leaves the solids: a thinner film over the same area.
        return settings_.filmThickness * (1.0f - 0.6f * dryness(run));
    }

    float WallRuns::runWidth(const WallRun &run) noexcept {
        return std::clamp(run.radius * 0.3f, 0.003f, 0.012f);
    }

    float WallRuns::hold(const WallRun &run) const noexcept {
        // Not every patch of wall holds the same (its texture, how the drop
        // struck): from half to one and a half times as much, by the run.
        const float vary = 0.5f + static_cast<float>(run.seed % 1024u) / 1023.0f;
        return settings_.filmThickness * kPi * kWallHoldRadius * kWallHoldRadius * vary;
    }

    float WallRuns::runHold(const WallRun &run, const float length) const noexcept {
        return runWidth(run) * settings_.filmThickness * 1.6f * length;
    }

    float WallRuns::targetRadius(const WallRun &run) const noexcept {
        // A wall keeps only what it holds round the landing; the rest is in the run.
        const float volume = std::min(run.volume, hold(run) * 1.5f);
        return std::sqrt(volume / settings_.filmThickness / (kPi * run.elongation));
    }

    bool WallRuns::deposit(const glm::vec3 position, const glm::vec3 normal, const glm::vec3 velocity,
                           const float volume, const std::uint64_t body, const float drop) {
        const float nl = glm::length(normal);
        if (!(nl > 1e-4f) || !std::isfinite(position.x + position.y + position.z)) return false;
        const glm::vec3 n = normal / nl;
        if (std::abs(n.y) >= kWallNormal) return false;
        if (!(volume > 0.0f) || settings_.maxRuns == 0) return true;
        const glm::vec3 v = std::isfinite(velocity.x + velocity.y + velocity.z) ? velocity : glm::vec3{0.0f};
        const float into = std::max(0.0f, -glm::dot(v, n));
        const glm::vec3 slide = v - n * glm::dot(v, n);
        const float sliding = glm::length(slide);
        const bool splashing = into > settings_.splashSpeed;
        const float ownRadius = std::sqrt(volume / settings_.filmThickness / kPi);

        // Join the run it lands in (newest first: usually the one the same
        // burst just made), or on the streak below one.
        WallRun *nearest = nullptr;
        float nearestDistance = 0.0f;
        for (auto it = runs_.rbegin(); it != runs_.rend(); ++it) {
            WallRun &run = *it;
            if (run.body != body || glm::dot(run.normal, n) < 0.9f) continue;
            const glm::vec3 offset = position - run.position;
            if (std::abs(glm::dot(offset, n)) > 0.02f) continue;
            const glm::vec3 across = offset - n * glm::dot(offset, n);
            const float distance = glm::length(across);
            const float reach = std::max(run.radius, run.target * 0.8f) * (1.0f + (run.elongation - 1.0f) * 0.5f);
            bool joins = splashing ? distance < reach * 0.9f : distance < reach + ownRadius * 0.5f;
            if (!joins && run.runLength > 0.0f) {
                const glm::vec3 down = downOn(run.normal);
                const float below = glm::dot(offset, down);
                const float side = glm::length(across - down * below);
                joins = !splashing && below > 0.0f && below < run.runLength && side < runWidth(run) * 3.0f;
            }
            if (joins) {
                const float share = volume / (run.volume + volume);
                if (dryness(run) >= 1.0f) {
                    // Fresh liquid on a dried run: it is all liquid again.
                    run.volume = 0.0f;
                }
                run.volume += volume;
                run.elongation = 1.0f + (run.elongation - 1.0f) * (1.0f - share);
                run.age *= 1.0f - share;
                run.target = targetRadius(run);
                return true;
            }
            if (!nearest || distance < nearestDistance) {
                nearest = &run;
                nearestDistance = distance;
            }
        }
        if (runs_.size() >= settings_.maxRuns) {
            if (nearest && nearestDistance < nearest->radius * 3.0f + ownRadius && dryness(*nearest) < 1.0f) {
                nearest->volume += volume;
                nearest->age *= 0.5f;
                nearest->target = targetRadius(*nearest);
                return true;
            }
            evictLeast();
        }

        WallRun run;
        run.position = position;
        run.normal = n;
        run.body = body;
        run.volume = volume;
        run.drop = std::max(drop, 0.0f);
        run.seed = nextSeed(seed_);
        // A drop striking at a slant leaves an ellipse as long as
        // 1 / sin(angle of impact) times its width (bloodstain analysis).
        if (sliding > 0.15f) {
            run.along = slide / sliding;
            const float sine = into / std::max(std::sqrt(into * into + sliding * sliding), 1e-4f);
            run.elongation = std::clamp(1.0f / std::max(sine, 0.25f), 1.0f, 4.0f);
        } else {
            run.along = downOn(n);
        }
        const float speed = std::sqrt(into * into + sliding * sliding);
        run.splash = std::clamp((speed - settings_.splashSpeed * 0.5f) / (settings_.splashSpeed * 2.0f), 0.0f, 1.0f);
        // It lands the size of the drop and spreads from there.
        run.radius = ownRadius * 0.35f;
        run.target = targetRadius(run);
        runs_.push_back(run);
        return true;
    }

    void WallRuns::step(const float seconds, std::vector<WallDrain> &drains) {
        if (seconds <= 0.0f || runs_.empty()) return;
        const float spread = 1.0f - std::exp(-seconds / settings_.spreadTime);
        std::size_t kept = 0;
        for (std::size_t i = 0; i < runs_.size(); ++i) {
            WallRun run = runs_[i];
            const bool wasDry = dryness(run) >= 1.0f;
            run.age += seconds;
            const float dry = dryness(run);
            if (!wasDry && dry >= 1.0f) {
                // Its liquid is gone (the residue is drawn, holding none).
                evaporated_ += run.volume;
                if (settings_.residue < 0.01f) continue;
            }
            const float target = run.target = targetRadius(run);
            run.radius += (target - run.radius) * (target > run.radius ? spread : spread * 0.25f);
            // More than the wall holds runs down it, slowing as it has
            // taken what there was and as it dries.
            const float excess = run.volume - hold(run);
            if (excess > 0.0f && dry < 0.5f) {
                const float floorAt = std::min(run.drop, kMaxRun);
                const float reach = std::min(floorAt, excess / (runWidth(run) * settings_.filmThickness * 1.6f));
                if (run.runLength < reach) {
                    const float slow = std::clamp(1.0f - run.runLength / std::max(reach, 1e-4f), 0.15f, 1.0f);
                    run.runLength = std::min(reach, run.runLength + settings_.runSpeed * slow * (1.0f - dry * 2.0f) * seconds);
                }
                // At the floor: what the wall and the streak do not hold
                // drains onto it, as fast as the run flows.
                if (run.runLength >= run.drop - 1e-4f) {
                    const float spare = run.volume - hold(run) - runHold(run, run.runLength);
                    const float rate = runWidth(run) * settings_.filmThickness * settings_.runSpeed * 4.0f;
                    const float out = std::min(spare, std::max(rate * seconds, spare * std::min(seconds * 2.0f, 1.0f)));
                    if (out > 0.0f) {
                        const glm::vec3 foot = run.position + downOn(run.normal) * run.drop + run.normal * 0.01f;
                        drains.push_back(WallDrain{foot, out});
                        run.volume -= out;
                    }
                }
            }
            runs_[kept++] = run;
        }
        runs_.resize(kept);
    }
}
