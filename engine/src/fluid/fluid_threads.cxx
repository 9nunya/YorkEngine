#include "engine/fluid/fluid_threads.hxx"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace york::engine::fluid {
    namespace {
        constexpr float kPi = std::numbers::pi_v<float>;
        // What leaves on its own: about a drip (4.6 mm across).
        constexpr float kDrip = 5.0e-8f;
        // Points of a stream lie at most this far apart as they leave (m).
        constexpr float kPourGap = 0.006f;
        constexpr float kLongestStep = 1.0f / 60.0f;

        float ballRadius(const float volume) { return std::cbrt(3.0f * std::max(volume, 0.0f) / (4.0f * kPi)); }

        float next(std::uint32_t &state) {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            return static_cast<float>(state & 0xFFFFFFu) / static_cast<float>(0xFFFFFF);
        }

        void across(const glm::vec3 axis, glm::vec3 &u, glm::vec3 &w) {
            u = glm::normalize(glm::cross(std::abs(axis.y) < 0.9f ? glm::vec3{0.0f, 1.0f, 0.0f} : glm::vec3{1.0f, 0.0f, 0.0f}, axis));
            w = glm::cross(axis, u);
        }
    }

    float Threads::random() { return next(seed_); }
    float Threads::snapLength() { return 9.0f + 13.0f * random() * random(); }

    double Threads::volume() const noexcept {
        double total = 0.0;
        for (const Thread &thread : threads_) {
            total += thread.owed;
            for (const Point &point : thread.points) total += point.volume;
        }
        return total;
    }

    void Threads::drop(const glm::vec3 position, const glm::vec3 velocity, const float volume, const float tail) {
        if (!(volume > 0.0f) || points_ + 4 > kMaxPoints) return;
        Thread thread;
        if (tail <= 0.0f) {
            thread.points.push_back({position, velocity, volume, ballRadius(volume), 0.0f, false});
        } else {
            // The drop, and what it draws out of where it hung.
            const float share[]{0.86f, 0.07f, 0.04f, 0.03f};
            for (int k = 0; k < 4; ++k) {
                const float back = static_cast<float>(k) / 3.0f;
                thread.points.push_back({position + glm::vec3{0.0f, tail * back, 0.0f}, velocity * (1.0f - 0.75f * back),
                                         volume * share[k], ballRadius(volume * share[k]), snapLength() * (k == 0 ? 0.7f : 1.6f), k < 3});
            }
        }
        points_ += thread.points.size();
        threads_.push_back(std::move(thread));
    }

    void Threads::pour(const std::uint64_t id, const glm::vec3 origin, const glm::vec3 velocity, const float volume,
                       const float seconds, const glm::vec3 gravity) {
        auto found = std::ranges::find_if(threads_, [id](const Thread &thread) { return thread.id == id; });
        if (found == threads_.end()) {
            threads_.push_back(Thread{});
            found = std::prev(threads_.end());
            found->id = id;
        }
        Thread &thread = *found;
        thread.quiet = 0.0f;
        thread.owed += volume;
        const float speed = glm::length(velocity);
        // Enough for a point: a stream's worth of length, or a whole drip.
        const float rate = seconds > 0.0f ? volume / seconds : 0.0f;
        const float each = std::max(rate * kPourGap / std::max(speed, 0.05f), 2.0e-9f);
        const int count = std::min(static_cast<int>(thread.owed / std::min(each, kDrip)), 24);
        for (int k = 0; k < count && points_ < kMaxPoints; ++k) {
            const float each_ = std::min(each, kDrip);
            const float ago = seconds * static_cast<float>(count - 1 - k) / static_cast<float>(std::max(count, 1));
            // Never quite even: it thickens, thins and sways as it runs, slowly
            // enough that neighbouring points agree and it stays one smooth line.
            thread.phase += 0.45f + 0.35f * random();
            const float part = std::min(thread.owed, each_ * (1.0f + 0.35f * std::sin(thread.phase)));
            glm::vec3 u{0.0f}, w{0.0f};
            if (speed > 1.0e-3f) across(velocity / speed, u, w);
            const glm::vec3 sway = (u * std::sin(thread.phase * 0.23f) + w * std::sin(thread.phase * 0.17f + 1.3f)) * speed * 0.012f;
            if (!thread.points.empty() && glm::distance(thread.points.back().position, origin) < 0.05f) thread.points.back().joined = true;
            // What left earlier in the frame has fallen for that long already;
            // without it every frame's points would be a step in the stream.
            thread.points.push_back({origin + velocity * ago + gravity * (0.5f * ago * ago), velocity + sway + gravity * ago, part, ballRadius(part) * 0.7f, snapLength() * 1.5f, false});
            thread.owed -= part;
            ++points_;
        }
    }

    void Threads::splash(const glm::vec3 origin, const glm::vec3 velocity, const float volume, const float spread) {
        if (!(volume > 0.0f)) return;
        const float speed = glm::length(velocity);
        const glm::vec3 axis = speed > 1.0e-4f ? velocity / speed : glm::vec3{0.0f, 1.0f, 0.0f};
        const int ligaments = std::clamp(static_cast<int>(std::sqrt(volume / 1.0e-9f) * 0.09f) + 2, 3, 34);
        std::vector<float> share(static_cast<std::size_t>(ligaments));
        float total = 0.0f;
        for (float &s : share) total += s = 0.15f + std::pow(random(), 2.5f);
        glm::vec3 u, w;
        across(axis, u, w);
        for (const float s : share) {
            const float own = volume * s / total;
            const float angle = spread * std::sqrt(random()), turn = 2.0f * kPi * random();
            const glm::vec3 way = axis * std::cos(angle) + (u * std::cos(turn) + w * std::sin(turn)) * std::sin(angle);
            const float fast = speed * (0.45f + 0.75f * random());
            const int count = 3 + static_cast<int>(random() * 6.0f);
            if (points_ + static_cast<std::size_t>(count) > kMaxPoints) return;
            const glm::vec3 bend = (u * (random() - 0.5f) + w * (random() - 0.5f)) * fast * 0.22f;
            const glm::vec3 start = origin + (u * (random() - 0.5f) + w * (random() - 0.5f)) * 0.012f;
            const float length = std::cbrt(own) * (2.0f + 3.0f * random());
            // As thick as its volume makes a strand that long, not a row of balls.
            const float slim = std::sqrt(own / (kPi * length));
            Thread thread;
            float weight = 0.0f;
            std::vector<float> weights(static_cast<std::size_t>(count));
            for (int k = 0; k < count; ++k) weight += weights[static_cast<std::size_t>(k)] = (k == 0 ? 1.4f : k + 1 == count ? 0.3f : 1.0f) * (0.75f + 0.5f * random());
            for (int k = 0; k < count; ++k) {
                const float back = static_cast<float>(k) / static_cast<float>(count - 1);
                const float part = own * weights[static_cast<std::size_t>(k)] / weight;
                thread.points.push_back({start - way * (length * back), way * (fast * (1.12f - 0.3f * back)) + bend * (back - 0.5f) * (back - 0.2f) * 2.0f,
                                         part, slim * (0.8f + 0.4f * random()), snapLength(), k + 1 < count});
            }
            points_ += thread.points.size();
            threads_.push_back(std::move(thread));
        }
    }

    void Threads::step(const float seconds, const glm::vec3 gravity, const Sweep &sweep, std::vector<ThreadLanding> &landings) {
        if (!(seconds > 0.0f)) return;
        const int steps = std::clamp(static_cast<int>(std::ceil(seconds / kLongestStep)), 1, 4);
        const float dt = std::min(seconds, kLongestStep * 4.0f) / static_cast<float>(steps);
        points_ = 0;
        for (Thread &thread : threads_) {
            thread.quiet += seconds;
            if (thread.id != 0 && thread.quiet > 0.5f) {
                // It stopped pouring; the last of it goes with what is left.
                if (!thread.points.empty()) thread.points.back().volume += thread.owed;
                thread.owed = 0.0f;
                thread.id = 0;
            }
            std::vector<Point> &points = thread.points;
            for (int n = 0; n < steps && !points.empty(); ++n) {
                for (std::size_t i = 0; i + 1 < points.size(); ++i) {
                    Point &a = points[i], &b = points[i + 1];
                    if (!a.joined) continue;
                    const glm::vec3 apart = b.position - a.position;
                    const float distance = glm::length(apart);
                    const float ball = 0.5f * (ballRadius(a.volume) + ballRadius(b.volume));
                    if (distance > a.snap * ball) {
                        a.joined = false;
                        continue;
                    }
                    // The neck holds its ends back a little (surface tension and viscosity).
                    const glm::vec3 difference = b.velocity - a.velocity;
                    const float mass = a.volume + b.volume;
                    const float hold = 1.0f - std::exp(-dt * 2.2f);
                    a.velocity += difference * (hold * b.volume / mass);
                    b.velocity -= difference * (hold * a.volume / mass);
                }
                std::size_t kept = 0;
                for (std::size_t i = 0; i < points.size(); ++i) {
                    Point point = points[i];
                    const float r = std::max(ballRadius(point.volume), 2.0e-4f);
                    // Air drag on a ball of it.
                    const float drag = 0.375f * 0.47f * 1.2f / (1000.0f * r) * glm::length(point.velocity);
                    point.velocity = (point.velocity + gravity * dt) / (1.0f + drag * dt);
                    const glm::vec3 to = point.position + point.velocity * dt;
                    if (const std::optional<ThreadHit> hit = sweep ? sweep(point.position, to) : std::nullopt) {
                        landings.push_back({*hit, point.velocity, point.volume, point.joined});
                        // What was joined to it ends there now.
                        if (kept > 0) points[kept - 1].joined = false;
                        continue;
                    }
                    point.position = to;
                    if (point.position.y < -1000.0f) continue;
                    points[kept++] = point;
                }
                points.resize(kept);
            }
            // The radius drawn follows the one each point has: slim in a
            // stretched thread, round once it is on its own.
            const float follow = 1.0f - std::exp(-seconds * 28.0f);
            for (std::size_t i = 0; i < points.size(); ++i) {
                const float ball = ballRadius(points[i].volume);
                const bool before = i > 0 && points[i - 1].joined, after = points[i].joined && i + 1 < points.size();
                float has = ball;
                if (before || after) {
                    float length = 0.0f;
                    if (before) length += 0.5f * glm::distance(points[i].position, points[i - 1].position);
                    if (after) length += 0.5f * glm::distance(points[i].position, points[i + 1].position);
                    has = std::min(ball, std::sqrt(points[i].volume / (kPi * std::max(length, 1.0e-5f))) * 1.12f);
                    // An end bulges: the liquid there is drawn back into it.
                    // Only the leading one; the tail runs out thin.
                    if (before != after) has = after ? glm::mix(has, ball, 0.22f) : has * 0.6f;
                }
                points[i].shown += (has - points[i].shown) * follow;
            }
            points_ += points.size();
        }
        std::erase_if(threads_, [](const Thread &thread) { return thread.points.empty() && thread.id == 0; });
    }

    void Threads::build(std::vector<render::FluidSegment> &out) const {
        for (const Thread &thread : threads_)
            for (std::size_t i = 0; i < thread.points.size(); ++i) {
                const Point &a = thread.points[i];
                if (a.joined && i + 1 < thread.points.size()) {
                    const Point &b = thread.points[i + 1];
                    const float distance = glm::distance(a.position, b.position);
                    const float ball = 0.5f * (ballRadius(a.volume) + ballRadius(b.volume));
                    const float strain = std::clamp(distance / std::max(a.snap * ball, 1.0e-6f), 0.0f, 1.0f);
                    const float neck = std::min(a.shown, b.shown) * std::sqrt(std::max(1.0f - strain * strain * 0.93f, 0.0f));
                    out.push_back({glm::vec4{a.position, a.shown}, glm::vec4{b.position, b.shown}, glm::vec4{neck, 0.0f, 0.0f, 0.0f}});
                    continue;
                }
                if (i > 0 && thread.points[i - 1].joined) continue; // drawn as the last end of its thread
                // On its own: a drop, a little drawn out behind when it is fast.
                const float speed = glm::length(a.velocity);
                const float tail = std::min(speed * 0.0045f, a.shown * 2.2f);
                const glm::vec3 back = speed > 1.0e-3f ? a.velocity / -speed * tail : glm::vec3{0.0f, 1.0e-5f, 0.0f};
                const float slim = a.shown * (1.0f - 0.12f * tail / std::max(a.shown * 2.2f, 1.0e-6f));
                out.push_back({glm::vec4{a.position, slim}, glm::vec4{a.position + back, slim * 0.42f},
                               glm::vec4{slim * 0.72f, 0.0f, 0.0f, 0.0f}});
            }
    }

    void LandingMarks::add(const glm::vec3 position, const glm::vec3 normal, const glm::vec3 velocity, const float volume) {
        const float drop = ballRadius(volume);
        if (drop < 1.5e-4f) return;
        const float into = std::max(-glm::dot(velocity, normal), 0.0f);
        const glm::vec3 slide = velocity + normal * into;
        const float sliding = glm::length(slide);
        // Falling faster it spreads wider: up to about four times the drop.
        const float radius = drop * std::clamp(1.5f + 0.42f * into, 1.5f, 3.6f);
        // Into a mark still wet: that one grows, until the pool shows itself.
        for (Mark &mark : marks_)
            if (mark.dryness < 0.6f && glm::distance(mark.position, position) < std::max(mark.target, radius) * 0.8f) {
                mark.volume += volume;
                mark.target = std::min(std::sqrt(mark.target * mark.target + radius * radius * 0.35f), 0.02f);
                mark.age *= 0.5f;
                return;
            }
        if (marks_.size() >= kMax) {
            const auto least = std::ranges::min_element(marks_, {}, [](const Mark &m) { return m.target / (1.0f + m.age * 0.1f); });
            *least = marks_.back();
            marks_.pop_back();
        }
        Mark mark;
        mark.position = position;
        mark.normal = normal;
        mark.volume = volume;
        mark.target = radius;
        mark.radius = radius * 0.5f;
        mark.seed = next(seed_);
        const float speed = std::sqrt(into * into + sliding * sliding);
        if (sliding > 0.2f) {
            mark.along = slide / sliding;
            mark.elongation = std::clamp(speed / std::max(into, 0.28f * speed), 1.0f, 3.5f);
            mark.target /= std::sqrt(mark.elongation);
        } else {
            mark.along = glm::normalize(glm::cross(normal, std::abs(normal.x) < 0.9f ? glm::vec3{1.0f, 0.0f, 0.0f} : glm::vec3{0.0f, 0.0f, 1.0f}));
        }
        // Only a drop of some size throws droplets out.
        mark.splash = std::clamp((speed - 2.6f) / 5.0f, 0.0f, 0.8f) * std::clamp(drop / 0.0022f, 0.0f, 1.0f);
        marks_.push_back(mark);
    }

    void LandingMarks::step(const float seconds, const float dryTime, const bool residue) {
        const float spread = 1.0f - std::exp(-seconds * 22.0f);
        for (Mark &mark : marks_) {
            mark.age += seconds;
            mark.radius += (mark.target - mark.radius) * spread;
            mark.dryness = dryTime > 0.0f ? std::clamp(mark.age / (dryTime * 0.35f), 0.0f, 1.0f) : 0.0f;
        }
        if (!residue) std::erase_if(marks_, [](const Mark &mark) { return mark.dryness >= 1.0f; });
    }

    void LandingMarks::build(std::vector<render::FluidStain> &out) const {
        for (const Mark &mark : marks_) {
            const float film = std::clamp(mark.volume / (kPi * mark.target * mark.target * mark.elongation), 3.5e-4f, 0.0014f);
            out.push_back({glm::vec4{mark.position, mark.radius}, glm::vec4{mark.normal, film * (1.0f - 0.5f * mark.dryness)},
                           glm::vec4{mark.along, mark.elongation}, glm::vec4{mark.seed, mark.dryness, 0.0f, mark.splash}});
        }
    }
}
