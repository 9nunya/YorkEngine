#include "engine/fluid/fluid_skin_runs.hxx"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace york::engine::fluid {
    namespace {
        constexpr float kPi = std::numbers::pi_v<float>;
        constexpr float kPlaceGap = 0.007f;   // m between the places of a trail
        constexpr float kWidth = 0.0024f;     // m, half a run's width
        constexpr float kFilm = 0.0011f;      // m deep in its middle, wet
        constexpr float kLetGo = 5.5e-8f;     // m^3: a hanging drop falls (4.7 mm across)
        constexpr float kFlows = 1.1e-8f;     // m^3 a head needs to move on
        constexpr float kDryAfter = 14.0f;    // s unfed until a trail is let go into the skin
        constexpr float kDrying = 8.0f;       // s it takes over that

        float ballRadius(const float volume) { return std::cbrt(3.0f * std::max(volume, 0.0f) / (4.0f * kPi)); }
    }

    float SkinRuns::random(std::uint32_t &state) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return static_cast<float>(state & 0xFFFFFFu) / static_cast<float>(0xFFFFFF);
    }

    double SkinRuns::volume() const noexcept {
        double total = 0.0;
        for (const Run &run : runs_) total += run.volume + run.hang;
        return total;
    }

    void SkinRuns::remove(const MeshPartInstance *mesh) {
        for (Run &run : runs_) run.into = -1;
        std::erase_if(runs_, [mesh](const Run &run) { return run.mesh == mesh; });
    }

    SkinRuns::Run *SkinRuns::start(MeshPartInstance &mesh, const MeshPartInstance::SkinPoint &at, const bool fed) {
        if (runs_.size() >= kMaxRuns) {
            // The one longest unfed goes.
            const auto oldest = std::ranges::max_element(runs_, {}, &Run::quiet);
            if (oldest->quiet < 1.0f) return nullptr;
            for (Run &other : runs_) other.into = -1;
            *oldest = std::move(runs_.back());
            runs_.pop_back();
        }
        Run run;
        run.mesh = &mesh;
        run.source = run.head = at;
        run.fed = fed;
        run.seed = static_cast<std::uint32_t>(random(seed_) * 1.0e7f) + 17u;
        run.size = fed ? 0.9f + 0.5f * random(run.seed) : 0.55f + 0.3f * random(run.seed);
        runs_.push_back(std::move(run));
        return &runs_.back();
    }

    void SkinRuns::feed(MeshPartInstance &mesh, const MeshPartInstance::SkinPoint &at, const float volume) {
        if (!(volume > 0.0f)) return;
        // One wound may have a few runs: a heavy bleed finds another way down
        // once the first is long, and then feeds them in turn.
        std::vector<std::size_t> own;
        for (std::size_t i = 0; i < runs_.size(); ++i)
            if (runs_[i].mesh == &mesh && runs_[i].fed && runs_[i].source.triangle == at.triangle && runs_[i].quiet < kDryAfter) own.push_back(i);
        const bool another = own.empty() || (own.size() < 3 && runs_[own.back()].places.size() > 14 &&
                                             runs_[own.back()].volume > kFlows * 1.5f && random(seed_) < 0.01f);
        if (another) {
            if (start(mesh, at, true) == nullptr) return;
            own.push_back(runs_.size() - 1);
        }
        // Most of it down the first.
        float left = volume;
        for (std::size_t k = 0; k < own.size(); ++k) {
            const float part = k + 1 == own.size() ? left : left * 0.6f;
            runs_[own[k]].volume += part;
            runs_[own[k]].quiet = 0.0f;
            left -= part;
        }
    }

    void SkinRuns::land(MeshPartInstance &mesh, const MeshPartInstance::SkinPoint &at, const float volume) {
        const glm::vec3 where = mesh.skinPlace(at).position;
        for (Run &run : runs_) {
            if (run.mesh != &mesh || run.quiet > kDryAfter) continue;
            for (const Place &place : run.places)
                if (glm::distance(place.position, where) < 0.008f) {
                    run.volume += volume;
                    run.quiet = std::min(run.quiet, 2.0f);
                    return;
                }
        }
        if (volume < kFlows * 1.6f) return;
        if (Run *run = start(mesh, at, false)) run->volume = volume;
    }

    void SkinRuns::step(const float seconds, const glm::vec3 gravity, const Look &look, const Fall &fall) {
        if (!(seconds > 0.0f)) return;
        const float pull = glm::length(gravity);
        const glm::vec3 down = pull > 1.0e-3f ? gravity / pull : glm::vec3{0.0f, -1.0f, 0.0f};
        MeshPartInstance *prepared = nullptr;
        for (Run &run : runs_) {
            if (run.mesh != prepared) run.mesh->prepareSkinPoints(), prepared = run.mesh;
            run.quiet += seconds;
            MeshPartInstance::SkinPlace at = run.mesh->skinPlace(run.head);
            const auto put = [&] {
                const float along = run.places.empty() ? 0.0f : run.places.back().along + kPlaceGap;
                // It starts as wide as the wound lets it and settles.
                const float wide = kWidth * run.size * (0.6f + 0.35f * random(run.seed) + 0.5f * std::pow(random(run.seed), 4.0f)) *
                                   (along < 0.02f ? 1.25f : 1.0f) * (0.75f + 0.25f * std::min(run.volume / (kFlows * 2.0f), 2.0f));
                run.places.push_back({run.head, at.position, at.normal, wide, kFilm, along});
                run.mesh->stainAt(run.head, wide * 2.1f, look.color, 0.35f, 0.8f, look.residue, look.clot, look.dryRate);
            };
            if (run.places.empty()) put();
            // How steeply the skin falls away here, and which way.
            const glm::vec3 slope = down - at.normal * glm::dot(down, at.normal);
            const float steep = glm::length(slope);
            const bool under = at.normal.y * -down.y < -0.35f; // the skin faces down here
            float moved = 0.0f;
            if (run.volume > kFlows && steep > (under ? 0.32f : 0.1f) && run.places.size() < kMaxPlaces && run.hang <= 0.0f) {
                // Down, a little the way it was going, and never quite straight.
                const glm::vec3 side = glm::cross(at.normal, slope / steep);
                // Dry skin holds its edge here and there, so it wanders by its own
                // length, not by the frame.
                const float s = run.places.back().along + run.owed, own = static_cast<float>(run.source.triangle % 97u) + run.size * 40.0f;
                const float sway = std::sin(s * 61.0f + own) * 0.34f + std::sin(s * 143.0f + own * 2.7f) * 0.3f +
                                   std::sin(s * 317.0f + own * 5.1f) * 0.22f;
                run.way = glm::normalize(run.way * 0.35f + slope / steep + side * sway);
                const float speed = std::min(0.05f * steep * std::sqrt(run.volume / kFlows), 0.35f);
                float left = std::min(speed * seconds, 0.03f);
                while (left > 1.0e-5f && run.places.size() < kMaxPlaces) {
                    const float stride = std::min(left, std::max(kPlaceGap - run.owed, 1.0e-4f));
                    const glm::vec3 before = at.position;
                    const bool on = run.mesh->walkSkin(run.head, run.way, stride);
                    at = run.mesh->skinPlace(run.head);
                    const float went = glm::distance(before, at.position);
                    moved += went;
                    run.owed += went;
                    left -= stride;
                    // The film it leaves behind is out of the head.
                    run.volume = std::max(run.volume - went * kWidth * 2.0f * run.size * 0.0003f, 0.0f);
                    if (run.owed >= kPlaceGap * 0.98f) {
                        run.owed = 0.0f;
                        put();
                    }
                    if (!on || run.volume < kFlows * 0.5f) break;
                }
            }
            // Into another's wet trail: the two are one from there.
            if (moved > 1.0e-5f && run.places.size() > 3)
                for (Run &other : runs_) {
                    if (&other == &run || other.mesh != run.mesh || other.into == &run - runs_.data() || other.places.size() < 4) continue;
                    const auto met = std::ranges::find_if(other.places, [&](const Place &place) {
                        return place.along > 0.02f && glm::distance(place.position, at.position) < 0.0055f;
                    });
                    if (met == other.places.end()) continue;
                    run.into = static_cast<int>(&other - runs_.data());
                    break;
                }
            if (run.into >= 0) {
                Run &other = runs_[static_cast<std::size_t>(run.into)];
                other.volume += run.volume;
                other.quiet = std::min(other.quiet, run.quiet);
                run.volume = 0.0f;
                continue;
            }
            run.stuck = moved > 1.0e-5f ? 0.0f : run.stuck + seconds;
            // As low as it can get and hanging: it gathers there and lets go.
            if (run.hang > 0.0f || (run.stuck > 0.12f && run.volume > kFlows && (under || at.normal.y * -down.y < 0.25f))) {
                const float flow = std::min(run.volume, std::max(run.volume * 4.0f * seconds, 1.0e-9f));
                run.volume -= flow;
                run.hang += flow;
                if (run.hang > kLetGo) run.held += seconds * 0.035f; // the neck gives
                if (steep > 0.75f && !under && run.hang < kLetGo * 0.5f) {
                    // Turned so it can run on.
                    run.volume += run.hang;
                    run.hang = run.held = 0.0f;
                } else if (run.held > 0.0055f) {
                    const float radius = ballRadius(run.hang);
                    fall(at.position + down * (radius + run.held), down * 0.12f, run.hang, run.held + radius);
                    run.hang = run.held = 0.0f;
                }
            } else if (run.stuck > 0.4f && run.volume > kFlows) {
                // It lies in a hollow, or on top: it widens there instead.
                for (std::size_t k = run.places.size() > 3 ? run.places.size() - 3 : 0; k < run.places.size(); ++k)
                    run.places[k].width = std::min(run.places[k].width + seconds * 0.0003f, 0.0042f);
                run.volume = std::max(run.volume - seconds * 1.5e-8f, 0.0f);
            }
        }
        // (Places in runs_ change below: whoever ran into another is on its own again,
        // and finds it at its next step.)
        if (std::ranges::any_of(runs_, [](const Run &run) { return run.quiet >= kDryAfter + kDrying; }))
            for (Run &run : runs_) run.into = -1;
        std::erase_if(runs_, [&](Run &run) {
            if (run.quiet < kDryAfter + kDrying) return false;
            // Dry: into the skin's own stain.
            run.mesh->prepareSkinPoints();
            for (const Place &place : run.places)
                run.mesh->stainAt(place.point, place.width * 1.9f, look.color, 0.8f, 0.25f, look.residue, look.clot, look.dryRate);
            return true;
        });
    }

    void SkinRuns::build(std::vector<render::FluidSegment> &trails, std::vector<render::FluidSegment> &threads) {
        MeshPartInstance *prepared = nullptr;
        for (Run &run : runs_) {
            if (!run.mesh->visible() || run.places.empty()) continue;
            if (run.mesh != prepared) run.mesh->prepareSkinPoints(), prepared = run.mesh;
            for (Place &place : run.places) {
                const MeshPartInstance::SkinPlace at = run.mesh->skinPlace(place.point);
                place.position = at.position;
                place.normal = at.normal;
            }
            const float dry = std::clamp((run.quiet - kDryAfter) / kDrying, 0.0f, 1.0f);
            const auto film = [&](const Place &place) {
                // Fullest at the head, where the liquid is.
                const float tip = std::clamp(1.0f - (run.places.back().along - place.along) / 0.025f, 0.0f, 1.0f);
                return place.film * (1.0f - 0.45f * dry) * (0.8f + 0.9f * tip * std::min(run.volume / kFlows, 1.5f));
            };
            const MeshPartInstance::SkinPlace head = run.mesh->skinPlace(run.head);
            for (std::size_t i = 0; i < run.places.size(); ++i) {
                const Place &a = run.places[i];
                const bool last = i + 1 == run.places.size();
                const glm::vec3 to = last ? head.position : run.places[i + 1].position;
                const float width = last ? a.width * 1.25f : run.places[i + 1].width;
                // A pose that folds the skin must not draw a line through the air.
                if (glm::distance(a.position, to) > 0.05f) continue;
                trails.push_back({glm::vec4{a.position, a.width}, glm::vec4{to, width},
                                  glm::vec4{film(a), last ? film(a) : film(run.places[i + 1]), dry, a.along}});
            }
            if (run.hang > 0.0f) {
                const float radius = ballRadius(run.hang);
                const glm::vec3 low = head.position - glm::vec3{0.0f, radius * 0.7f + run.held, 0.0f};
                const float root = std::min(radius * 0.8f, 0.0016f);
                threads.push_back({glm::vec4{head.position, root}, glm::vec4{low, radius},
                                   glm::vec4{std::max(root * (1.0f - run.held / 0.0075f), 3.0e-4f), 0.0f, 0.0f, 0.0f}});
            }
        }
    }
}
