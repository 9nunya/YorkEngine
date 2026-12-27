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
        for (const Curtain &curtain : curtains_) {
            total += curtain.owed;
            for (const auto &row : curtain.rows)
                for (const Knot &knot : row) total += knot.alive ? knot.volume : 0.0f;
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

    void Threads::sheet(const std::uint64_t id, const glm::vec3 a, const glm::vec3 b, const glm::vec3 velocity, const float volume,
                        const float seconds, const glm::vec3 gravity) {
        auto found = std::ranges::find(curtains_, id, &Curtain::id);
        if (found == curtains_.end()) {
            curtains_.push_back(Curtain{});
            found = std::prev(curtains_.end());
            found->id = id;
            found->columns = static_cast<std::size_t>(std::clamp(glm::distance(a, b) / 0.008f, 3.0f, 40.0f)) + 1;
            for (std::size_t k = 0; k < found->columns; ++k)
                found->weak.push_back(std::clamp(0.5f + 0.5f * std::sin(static_cast<float>(k) * 2.1f + random() * 1.6f), 0.0f, 1.0f));
        }
        Curtain &curtain = *found;
        curtain.quiet = 0.0f;
        curtain.owed += volume;
        const float speed = std::max(glm::length(velocity), 0.05f);
        const int rows = std::clamp(static_cast<int>(std::ceil(speed * seconds / 0.012f)), 1, 4);
        for (int r = 0; r < rows && points_ + curtain.columns < kMaxPoints; ++r) {
            const float ago = seconds * static_cast<float>(rows - 1 - r) / static_cast<float>(rows);
            const float part = curtain.owed / static_cast<float>(rows - r);
            curtain.owed -= part;
            curtain.phase += 0.21f;
            std::vector<Knot> row(curtain.columns);
            float total = 0.0f;
            for (std::size_t k = 0; k < row.size(); ++k) {
                const float x = static_cast<float>(k);
                // Fuller here, thinner there, drifting along the line as it runs.
                total += row[k].volume = 1.0f + 0.4f * std::sin(x * 0.55f + curtain.phase) + 0.3f * std::sin(x * 1.37f - curtain.phase * 0.6f) + 0.2f * random();
            }
            for (std::size_t k = 0; k < row.size(); ++k) {
                Knot &knot = row[k];
                knot.volume *= part / total;
                knot.position = glm::mix(a, b, static_cast<float>(k) / static_cast<float>(row.size() - 1)) + velocity * ago + gravity * (0.5f * ago * ago);
                knot.velocity = velocity + gravity * ago;
                knot.tear = 1.5e-5f + 8.0e-5f * curtain.weak[k] * (0.6f + 0.4f * std::sin(curtain.phase * 0.7f + static_cast<float>(k) * 1.9f)) + 1.5e-5f * random();
                knot.depth = 1.0e-3f;
            }
            points_ += row.size();
            curtain.rows.push_back(std::move(row));
        }
    }

    void Threads::stepCurtains(const float seconds, const float dt, const int steps, const glm::vec3 gravity, const Sweep &sweep,
                               std::vector<ThreadLanding> &landings) {
        constexpr float kApart = 0.07f; // m: rows further apart than this are not one sheet
        for (Curtain &curtain : curtains_) {
            curtain.quiet += seconds;
            auto &rows = curtain.rows;
            const auto at = [&rows, &curtain](const std::size_t r, const std::size_t k, const int dr, const int dk) -> Knot * {
                const auto rr = static_cast<std::ptrdiff_t>(r) + dr, kk = static_cast<std::ptrdiff_t>(k) + dk;
                if (rr < 0 || kk < 0 || rr >= static_cast<std::ptrdiff_t>(rows.size()) || kk >= static_cast<std::ptrdiff_t>(curtain.columns)) return nullptr;
                Knot &knot = rows[static_cast<std::size_t>(rr)][static_cast<std::size_t>(kk)];
                return knot.alive ? &knot : nullptr;
            };
            for (int n = 0; n < steps; ++n) {
                for (std::size_t r = 0; r < rows.size(); ++r)
                    for (std::size_t k = 0; k < curtain.columns; ++k) {
                        Knot &knot = rows[r][k];
                        if (!knot.alive) continue;
                        // Neighbours share their speed a little.
                        for (Knot *other : {at(r, k, 1, 0), at(r, k, 0, 1)}) {
                            if (other == nullptr || glm::distance(other->position, knot.position) > kApart) continue;
                            const glm::vec3 difference = (other->velocity - knot.velocity) * ((1.0f - std::exp(-dt * 5.0f)) * 0.5f);
                            knot.velocity += difference;
                            other->velocity -= difference;
                        }
                        // A free side is drawn into the sheet by its surface
                        // tension, faster the thinner it is, gathering a rim.
                        Knot *left = at(r, k, 0, -1), *right = at(r, k, 0, 1);
                        if ((left == nullptr) != (right == nullptr) && glm::dot(knot.surface, knot.surface) == 0.0f) {
                            Knot *in = left != nullptr ? left : right;
                            const glm::vec3 to = in->position - knot.position;
                            const float distance = glm::length(to);
                            const float draw = std::min(std::sqrt(2.0f * 0.055f / (1050.0f * std::max(in->depth, 5.0e-5f))), 1.2f) *
                                               0.6f;
                            if (distance < 0.0035f) {
                                // Taken up into its neighbour, which is the rim now.
                                in->velocity = (in->velocity * in->volume + knot.velocity * knot.volume) / (in->volume + knot.volume);
                                in->volume += knot.volume;
                                knot.alive = false;
                                continue;
                            }
                            const glm::vec3 inward = to / distance;
                            const float closing = glm::dot(knot.velocity - in->velocity, inward);
                            knot.velocity += inward * ((draw - closing) * (1.0f - std::exp(-dt * 25.0f)));
                        }
                    }
                for (std::vector<Knot> &row : rows)
                    for (Knot &knot : row) {
                        if (!knot.alive) continue;
                        const bool sliding = glm::dot(knot.surface, knot.surface) > 0.0f;
                        glm::vec3 pull = gravity;
                        if (sliding) {
                            // Down along the surface, held back by it: thin liquid creeps.
                            pull -= knot.surface * glm::dot(gravity, knot.surface);
                            knot.velocity -= knot.surface * glm::dot(knot.velocity, knot.surface);
                            knot.velocity /= 1.0f + dt * 9.0f;
                        }
                        knot.velocity += pull * dt;
                        const glm::vec3 to = knot.position + knot.velocity * dt;
                        if (const auto hit = sweep ? sweep(knot.position, to) : std::nullopt) {
                            const glm::vec3 normal = hit->normal;
                            const glm::vec3 along = knot.velocity - normal * glm::dot(knot.velocity, normal);
                            // Level ground takes it; anything it can run off carries it on.
                            bool level = normal.y > 0.9f || hit->takes;
                            glm::vec3 off{0.0f};
                            if (level && !hit->takes) {
                                // The top of something round is level too, and so is the
                                // brink of a table: feel a little way about.
                                for (const glm::vec3 way : {glm::vec3{0.06f, 0.0f, 0.0f}, glm::vec3{-0.06f, 0.0f, 0.0f}, glm::vec3{0.0f, 0.0f, 0.06f}, glm::vec3{0.0f, 0.0f, -0.06f}}) {
                                    const glm::vec3 over = hit->position + way + normal * 0.012f;
                                    const auto felt = sweep(over, over - normal * 0.05f);
                                    if (!felt || felt->position.y < hit->position.y - 0.006f) level = false, off += way * 2.0f;
                                }
                            }
                            if (level) {
                                landings.push_back({*hit, knot.velocity, knot.volume, true});
                                knot.alive = false;
                                knot.was = Knot::Was::Landed;
                                knot.position = hit->position + normal * 0.0015f;
                                continue;
                            }
                            knot.position = hit->position + normal * 0.0015f;
                            knot.velocity = along + off;
                            knot.surface = normal;
                            continue;
                        }
                        knot.position = to;
                        if (sliding) {
                            // Still on it? It clings a little way round the underside.
                            const auto under = knot.surface.y > -0.55f ? sweep(to + knot.surface * 0.004f, to - knot.surface * 0.02f) : std::nullopt;
                            if (under && glm::dot(under->normal, knot.surface) > 0.3f) {
                                knot.surface = under->normal;
                                knot.position = under->position + under->normal * 0.0015f;
                                // It came to rest: a pool from here.
                                knot.rested = glm::length(knot.velocity) < 0.02f ? knot.rested + dt : 0.0f;
                                if (knot.rested > (knot.surface.y > 0.97f ? 0.05f : 0.6f)) {
                                    landings.push_back({*under, knot.velocity, knot.volume, true});
                                    knot.alive = false;
                                    knot.was = Knot::Was::Landed;
                                }
                            } else knot.surface = glm::vec3{0.0f};
                        }
                        if (knot.position.y < -1000.0f) knot.alive = false;
                    }
            }
            // Rows that crowd up behind each other where it slows are one: the
            // sheet stays evenly drawn, and what it costs follows its size, not
            // how long it has been running.
            for (std::size_t r = 0; r + 1 < rows.size();) {
                float apart = 0.0f, count = 0.0f;
                for (std::size_t k = 0; k < curtain.columns; ++k)
                    if (rows[r][k].alive && rows[r + 1][k].alive) apart += glm::distance(rows[r][k].position, rows[r + 1][k].position), count += 1.0f;
                if (count == 0.0f || apart > 0.0085f * count) {
                    ++r;
                    continue;
                }
                for (std::size_t k = 0; k < curtain.columns; ++k) {
                    Knot &first = rows[r][k], &second = rows[r + 1][k];
                    if (!second.alive) continue;
                    if (!first.alive) {
                        first = second;
                        continue;
                    }
                    const float share = second.volume / (first.volume + second.volume);
                    first.velocity = glm::mix(first.velocity, second.velocity, share);
                    // It stays where one of them was: on the surface.
                    if (share > 0.5f) first.position = second.position, first.surface = second.surface;
                    first.volume += second.volume;
                    first.rested = std::min(first.rested, second.rested);
                }
                rows.erase(rows.begin() + static_cast<std::ptrdiff_t>(r) + 1);
                ++r;
            }
            // How deep it is at each knot, and where that is too little to hold.
            for (std::size_t r = 0; r < rows.size(); ++r)
                for (std::size_t k = 0; k < curtain.columns; ++k) {
                    Knot &knot = rows[r][k];
                    if (!knot.alive) continue;
                    const auto span = [&](const Knot *one, const Knot *two) {
                        float total = 0.0f;
                        for (const Knot *other : {one, two})
                            total += other != nullptr ? 0.5f * std::min(glm::distance(other->position, knot.position), kApart) : 0.002f;
                        return std::max(total, 0.002f);
                    };
                    Knot *left = at(r, k, 0, -1), *right = at(r, k, 0, 1);
                    // (Over three rows: rows do not carry the same, the sheet is even.)
                    const Knot *above = at(r, k, -1, 0), *below = at(r, k, 1, 0);
                    const float held = (knot.volume * 2.0f + (above != nullptr ? above->volume : knot.volume) + (below != nullptr ? below->volume : knot.volume)) * 0.25f;
                    knot.depth = held / (span(above, below) * span(left, right));
                    const bool sliding = glm::dot(knot.surface, knot.surface) > 0.0f;
                    if (sliding || knot.depth > knot.tear || (left == nullptr && right == nullptr)) continue;
                    // It parts here, and what it held goes to either side.
                    const float share = left != nullptr && right != nullptr ? 0.5f : 1.0f;
                    if (left != nullptr) left->volume += knot.volume * share;
                    if (right != nullptr) right->volume += knot.volume * share;
                    knot.alive = false;
                }
            // Knots with nothing left beside them are a thread, not a sheet.
            for (std::size_t k = 0; k < curtain.columns; ++k) {
                Thread thread;
                const auto end = [&] {
                    if (!thread.points.empty()) {
                        points_ += thread.points.size();
                        threads_.push_back(std::move(thread));
                    }
                    thread = Thread{};
                };
                for (std::size_t r = 0; r < rows.size(); ++r) {
                    Knot &knot = rows[r][k];
                    const bool lone = knot.alive && glm::dot(knot.surface, knot.surface) == 0.0f && at(r, k, 0, -1) == nullptr && at(r, k, 0, 1) == nullptr;
                    if (!lone || (!thread.points.empty() && glm::distance(thread.points.back().position, knot.position) > kApart)) end();
                    if (!lone) continue;
                    if (!thread.points.empty()) thread.points.back().joined = true;
                    // It holds a while longer than it is stretched now.
                    const Knot *next = at(r, k, 1, 0);
                    const float stretched = next != nullptr ? glm::distance(next->position, knot.position) / std::max(ballRadius(knot.volume), 1.0e-4f) : 0.0f;
                    thread.points.push_back({knot.position, knot.velocity, knot.volume, std::min(ballRadius(knot.volume), 0.0016f),
                                             std::max(snapLength(), stretched * (1.3f + 1.8f * random())), false});
                    knot.alive = false;
                }
                end();
            }
            const auto dead = [](const std::vector<Knot> &row) { return std::ranges::none_of(row, &Knot::alive); };
            // (One row of what is over is kept: the outline is drawn to it.)
            while (!rows.empty() && dead(rows.front()) && (rows.size() == 1 || dead(rows[1]))) rows.erase(rows.begin());
            // What is torn out goes along with what is left round it.
            for (std::size_t r = 0; r < rows.size(); ++r)
                for (std::size_t k = 0; k < curtain.columns; ++k) {
                    Knot &knot = rows[r][k];
                    if (knot.alive || knot.was != Knot::Was::Torn) continue;
                    glm::vec3 moving{0.0f};
                    float count = 0.0f;
                    for (const Knot *other : {at(r, k, 0, -1), at(r, k, 0, 1), at(r, k, -1, 0), at(r, k, 1, 0)})
                        if (other != nullptr) moving += other->velocity, count += 1.0f;
                    if (count > 0.0f) knot.velocity = moving / count;
                    else knot.velocity += gravity * seconds;
                    knot.position += knot.velocity * seconds;
                }
            for (const auto &row : rows) points_ += row.size();
        }
        std::erase_if(curtains_, [](const Curtain &curtain) { return curtain.rows.empty() && curtain.quiet > 0.25f; });
    }

    void Threads::buildSheets(std::vector<render::FluidSheetVertex> &out) const {
        for (const Curtain &curtain : curtains_) {
            const auto &rows = curtain.rows;
            const std::size_t columns = curtain.columns;
            // Where each knot is drawn. One torn out has no place of its own any
            // more: it lies evenly between what is left round its hole.
            std::vector<glm::vec3> places;
            places.reserve(rows.size() * columns);
            for (const auto &row : rows)
                for (const Knot &knot : row) places.push_back(knot.position);
            const auto torn = [](const Knot &knot) { return !knot.alive && knot.was == Knot::Was::Torn; };
            for (int pass = 0; pass < 12; ++pass)
                for (std::size_t r = 0; r < rows.size(); ++r)
                    for (std::size_t k = 0; k < columns; ++k) {
                        if (!torn(rows[r][k])) continue;
                        const std::size_t here = r * columns + k;
                        glm::vec3 sum{0.0f};
                        float count = 0.0f;
                        if (k > 0 && k + 1 < columns) sum += places[here - 1] + places[here + 1], count += 2.0f;
                        if (r > 0 && r + 1 < rows.size()) sum += places[here - columns] + places[here + columns], count += 2.0f;
                        if (count > 0.0f) places[here] = sum / count;
                    }
            // A tear drawn shut has closed: its two sides are one again.
            const auto closed = [&](const std::size_t r, const std::size_t k) {
                std::size_t from = k, to = k;
                while (from > 0 && torn(rows[r][from])) --from;
                while (to + 1 < columns && torn(rows[r][to])) ++to;
                return !torn(rows[r][from]) && !torn(rows[r][to]) && glm::distance(places[r * columns + from], places[r * columns + to]) < 0.03f;
            };
            // How whole the sheet is at a knot, from what is left round it: its
            // outline is where that passes one half, a smooth line through the
            // cells and never along them.
            const auto held = [&](const std::size_t r, const std::size_t k) {
                const auto is = [&](const int dr, const int dk) {
                    const auto rr = static_cast<std::ptrdiff_t>(r) + dr, kk = static_cast<std::ptrdiff_t>(k) + dk;
                    // Beyond the first and last rows it goes on: it is being poured, or lands.
                    if (kk < 0 || kk >= static_cast<std::ptrdiff_t>(columns)) return 0.0f;
                    const auto row = static_cast<std::size_t>(std::clamp<std::ptrdiff_t>(rr, 0, static_cast<std::ptrdiff_t>(rows.size()) - 1));
                    const Knot &knot = rows[row][static_cast<std::size_t>(kk)];
                    return !torn(knot) || closed(row, static_cast<std::size_t>(kk)) ? 1.0f : 0.0f;
                };
                const float round = (is(-1, 0) + is(1, 0) + is(0, -1) + is(0, 1)) * 0.17f + (is(-1, -1) + is(-1, 1) + is(1, -1) + is(1, 1)) * 0.08f;
                return is(0, 0) > 0.0f ? 0.42f + 0.58f * round : 0.5f * round;
            };
            const auto vertex = [&](const std::size_t r, const std::size_t k) {
                const Knot &knot = rows[r][k];
                const glm::vec3 down = places[std::min(r + 1, rows.size() - 1) * columns + k] - places[(r > 0 ? r - 1 : 0) * columns + k];
                const glm::vec3 over = places[r * columns + std::min(k + 1, columns - 1)] - places[r * columns + (k > 0 ? k - 1 : 0)];
                glm::vec3 normal = glm::cross(down, over);
                const float length = glm::length(normal);
                normal = length > 1.0e-9f ? normal / length : glm::vec3{0.0f, 1.0f, 0.0f};
                if (glm::dot(knot.surface, knot.surface) > 0.0f) normal = knot.surface;
                return render::FluidSheetVertex{glm::vec4{places[r * columns + k], std::clamp(knot.depth, 5.0e-5f, 0.002f)}, glm::vec4{normal, held(r, k)}};
            };
            if (rows.size() < 2) continue;
            std::vector<render::FluidSheetVertex> knots;
            knots.reserve(rows.size() * columns);
            for (std::size_t r = 0; r < rows.size(); ++r)
                for (std::size_t k = 0; k < columns; ++k) knots.push_back(vertex(r, k));
            // Between four knots along a line, by Catmull and Rom. One that is
            // gone or far off is left out: the line goes straight on instead.
            const auto between = [](const glm::vec4 before, const glm::vec4 a, const glm::vec4 b, const glm::vec4 after, const float t) {
                const glm::vec4 leave = 0.5f * (b - before), arrive = 0.5f * (after - a);
                const float t2 = t * t, t3 = t2 * t;
                return a * (2.0f * t3 - 3.0f * t2 + 1.0f) + leave * (t3 - 2.0f * t2 + t) + b * (3.0f * t2 - 2.0f * t3) + arrive * (t3 - t2);
            };
            struct Knit {
                glm::vec4 position{0.0f}, normal{0.0f};
            };
            const auto fetch = [&](const std::ptrdiff_t r, const std::ptrdiff_t k, const std::size_t nearR, const std::size_t nearK,
                                   const std::size_t farR, const std::size_t farK) {
                const render::FluidSheetVertex &near = knots[nearR * columns + nearK];
                if (r >= 0 && k >= 0 && r < static_cast<std::ptrdiff_t>(rows.size()) && k < static_cast<std::ptrdiff_t>(columns)) {
                    const render::FluidSheetVertex &there = knots[static_cast<std::size_t>(r) * columns + static_cast<std::size_t>(k)];
                    if (glm::distance(glm::vec3{there.position}, glm::vec3{near.position}) < 0.07f) return Knit{there.position, there.normal};
                }
                const render::FluidSheetVertex &far = knots[farR * columns + farK];
                return Knit{2.0f * near.position - far.position, 2.0f * near.normal - far.normal};
            };
            // The sheet is one curved surface through its knots: flat from knot
            // to knot it cut into what it ran over, and tore along straight lines.
            constexpr int kAcross = 2;
            for (std::size_t r = 0; r + 1 < rows.size(); ++r) {
                float longest = 0.0f;
                for (std::size_t k = 0; k < columns; ++k) {
                    const float length = glm::distance(places[r * columns + k], places[(r + 1) * columns + k]);
                    if (length <= 0.07f) longest = std::max(longest, length);
                }
                const int down = std::clamp(static_cast<int>(std::ceil(longest / 0.008f)), 1, 6);
                for (std::size_t k = 0; k + 1 < columns; ++k) {
                    const Knot *corner[]{&rows[r][k], &rows[r][k + 1], &rows[r + 1][k + 1], &rows[r + 1][k]};
                    // Nothing of it left here, unless the tear it lies in has closed.
                    if (std::ranges::none_of(corner, [](const Knot *knot) { return knot->alive; }) &&
                        !(torn(rows[r][k]) && closed(r, k)) && !(torn(rows[r][k + 1]) && closed(r, k + 1)) &&
                        !(torn(rows[r + 1][k]) && closed(r + 1, k)) && !(torn(rows[r + 1][k + 1]) && closed(r + 1, k + 1))) continue;
                    const std::size_t here = r * columns + k;
                    if (glm::distance(places[here], places[here + columns]) > 0.07f || glm::distance(places[here + 1], places[here + columns + 1]) > 0.07f ||
                        glm::distance(places[here], places[here + 1]) > 0.05f) continue;
                    // The four rows round this cell, each along its length, then across them.
                    render::FluidSheetVertex grid[7][kAcross + 1];
                    for (int x = 0; x <= kAcross; ++x) {
                        const float u = static_cast<float>(x) / kAcross;
                        Knit line[4];
                        for (int y = 0; y < 4; ++y) {
                            const std::ptrdiff_t rr = static_cast<std::ptrdiff_t>(r) + y - 1;
                            const std::size_t nearR = y < 2 ? r : r + 1, farR = y < 2 ? r + 1 : r;
                            Knit four[4];
                            for (int z = 0; z < 4; ++z) {
                                const std::ptrdiff_t kk = static_cast<std::ptrdiff_t>(k) + z - 1;
                                const std::size_t nearK = z < 2 ? k : k + 1, farK = z < 2 ? k + 1 : k;
                                const bool inRow = y == 1 || y == 2, inColumn = z == 1 || z == 2;
                                four[z] = inRow ? fetch(rr, kk, nearR, nearK, nearR, farK)
                                                : inColumn ? fetch(rr, kk, nearR, nearK, farR, nearK) : Knit{};
                            }
                            if (y == 0 || y == 3) {
                                // The outer rows only bend the inner ones: straight between their own knots.
                                line[y] = {glm::mix(four[1].position, four[2].position, u), glm::mix(four[1].normal, four[2].normal, u)};
                            } else {
                                line[y] = {between(four[0].position, four[1].position, four[2].position, four[3].position, u),
                                           between(four[0].normal, four[1].normal, four[2].normal, four[3].normal, u)};
                            }
                        }
                        for (int y = 0; y <= down; ++y) {
                            const float v = static_cast<float>(y) / static_cast<float>(down);
                            glm::vec4 position = between(line[0].position, line[1].position, line[2].position, line[3].position, v);
                            const glm::vec4 normal = between(line[0].normal, line[1].normal, line[2].normal, line[3].normal, v);
                            position.w = std::clamp(position.w, 5.0e-5f, 0.002f);
                            grid[y][x] = {position, glm::vec4{glm::vec3{normal}, std::clamp(normal.w, 0.0f, 1.0f)}};
                        }
                    }
                    for (int y = 0; y < down; ++y)
                        for (int x = 0; x < kAcross; ++x)
                            out.insert(out.end(), {grid[y][x], grid[y][x + 1], grid[y + 1][x + 1], grid[y][x], grid[y + 1][x + 1], grid[y + 1][x]});
                }
            }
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
        // (A sheet is held together by its neighbours: two steps a frame will do.)
        const int coarse = std::min(steps, 2);
        stepCurtains(seconds, dt * static_cast<float>(steps) / static_cast<float>(coarse), coarse, gravity, sweep, landings);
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

    // A strand is one curve through its points, as thick everywhere as the volume
    // there makes it: drawn point by point it was a string of beads. It narrows
    // only where it is about to part.
    void Threads::build(std::vector<render::FluidSegment> &out) const {
        constexpr int kPieces = 3;
        std::vector<float> radii, smooth;
        for (const Thread &thread : threads_) {
            const std::vector<Point> &points = thread.points;
            for (std::size_t from = 0; from < points.size();) {
                std::size_t to = from;
                while (points[to].joined && to + 1 < points.size()) ++to;
                if (to == from) {
                    // On its own: a drop, a little drawn out behind when it is fast.
                    const Point &a = points[from++];
                    const float speed = glm::length(a.velocity);
                    const float tail = std::min(speed * 0.0045f, a.shown * 2.2f);
                    const glm::vec3 back = speed > 1.0e-3f ? a.velocity / -speed * tail : glm::vec3{0.0f, 1.0e-5f, 0.0f};
                    const float slim = a.shown * (1.0f - 0.12f * tail / std::max(a.shown * 2.2f, 1.0e-6f));
                    out.push_back({glm::vec4{a.position, slim}, glm::vec4{a.position + back, slim * 0.42f},
                                   glm::vec4{slim * 0.72f, 0.0f, 0.0f, 0.0f}});
                    continue;
                }
                const std::size_t count = to - from + 1;
                radii.resize(count);
                for (std::size_t k = 0; k < count; ++k) {
                    const Point &p = points[from + k];
                    const float length = 0.5f * ((k > 0 ? glm::distance(p.position, points[from + k - 1].position) : 0.0f) +
                                                 (k + 1 < count ? glm::distance(p.position, points[from + k + 1].position) : 0.0f));
                    // Thicker than a round strand of its volume is a ball on a string.
                    radii[k] = std::min(p.shown, 1.15f * std::sqrt(p.volume / (kPi * std::max(length, 1.0e-6f))));
                }
                for (int pass = 0; pass < 2; ++pass) {
                    smooth = radii;
                    for (std::size_t k = 0; k < count; ++k)
                        radii[k] = 0.5f * smooth[k] + 0.25f * (smooth[k > 0 ? k - 1 : 0] + smooth[std::min(k + 1, count - 1)]);
                }
                // It runs out to a tip behind and has a small round head, not two blunt ends.
                radii.front() *= 0.62f;
                radii.back() *= 0.16f;
                if (count > 3) radii[count - 2] *= 0.66f;
                for (std::size_t k = 0; k + 1 < count; ++k) {
                    const Point &a = points[from + k], &b = points[from + k + 1];
                    const glm::vec3 before = k > 0 ? points[from + k - 1].position : a.position;
                    const glm::vec3 after = k + 2 < count ? points[from + k + 2].position : b.position;
                    const glm::vec3 leave = 0.5f * (b.position - before), arrive = 0.5f * (after - a.position);
                    const float ball = 0.5f * (ballRadius(a.volume) + ballRadius(b.volume));
                    const float strain = std::clamp(glm::distance(a.position, b.position) / std::max(a.snap * ball, 1.0e-6f), 0.0f, 1.0f);
                    const float parting = std::clamp((strain - 0.65f) / 0.35f, 0.0f, 1.0f);
                    const auto at = [&](const float t) {
                        const float t2 = t * t, t3 = t2 * t, waist = 4.0f * t * (1.0f - t);
                        return glm::vec4{a.position * (2.0f * t3 - 3.0f * t2 + 1.0f) + leave * (t3 - 2.0f * t2 + t) +
                                             b.position * (3.0f * t2 - 2.0f * t3) + arrive * (t3 - t2),
                                         glm::mix(radii[k], radii[k + 1], t) * (1.0f - 0.7f * parting * parting * waist)};
                    };
                    glm::vec4 last = at(0.0f);
                    for (int piece = 1; piece <= kPieces; ++piece) {
                        const glm::vec4 next = at(static_cast<float>(piece) / kPieces);
                        // (A neck no thinner than the ends: the piece is a plain cone.)
                        out.push_back({last, next, glm::vec4{0.5f * (last.w + next.w), 0.0f, 0.0f, 0.0f}});
                        last = next;
                    }
                }
                from = to + 1;
            }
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
