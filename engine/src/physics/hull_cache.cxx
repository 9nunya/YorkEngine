#include "engine/physics/detail/hull_cache.hxx"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>

namespace york::engine::physics::detail {
    namespace {
        struct Plane {
            glm::vec3 normal;
            glm::vec3 vertex;
        };

        using Vec3d = struct { double x, y, z; };

        double dotd(const Vec3d &a, const Vec3d &b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

        Vec3d widen(glm::vec3 v) { return {v.x, v.y, v.z}; }

        // Solves the symmetric positive semi-definite system G w = h of size n
        // (1..3) by Cramer's rule in double. False when singular.
        bool solveGram(int n, const double g[3][3], const double h[3], double w[3]) {
            if (n == 1) {
                if (!(g[0][0] > 1e-12)) return false;
                w[0] = h[0] / g[0][0];
                return true;
            }
            if (n == 2) {
                const double det = g[0][0] * g[1][1] - g[0][1] * g[1][0];
                if (!(det > 1e-12)) return false;
                w[0] = (h[0] * g[1][1] - g[0][1] * h[1]) / det;
                w[1] = (g[0][0] * h[1] - h[0] * g[1][0]) / det;
                return true;
            }
            const double det = g[0][0] * (g[1][1] * g[2][2] - g[1][2] * g[2][1]) -
                               g[0][1] * (g[1][0] * g[2][2] - g[1][2] * g[2][0]) +
                               g[0][2] * (g[1][0] * g[2][1] - g[1][1] * g[2][0]);
            if (!(std::abs(det) > 1e-12)) return false;
            const auto replaced = [&](int column) {
                double m[3][3];
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 3; ++c)
                        m[r][c] = c == column ? h[r] : g[r][c];
                return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) -
                       m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                       m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
            };
            for (int i = 0; i < 3; ++i) w[i] = replaced(i) / det;
            return true;
        }

        // Upper bounds of x - midpoint along each signed axis for every x
        // satisfying all halfspaces n . (x - vertex) <= 0, proved by a
        // nonnegative combination of at most three incident normals equal to
        // the axis up to a bounded residual (Farkas). False if any of the six
        // axes cannot be certified, in which case the caller must not prune.
        bool certifyBox(const std::vector<glm::vec3> &points, const std::vector<Plane> &planes,
                        glm::vec3 vertexMin, glm::vec3 vertexMax, glm::vec3 mid,
                        glm::vec3 &outMin, glm::vec3 &outMax) {
            if (planes.size() < 4) return false;
            const Vec3d midd = widen(mid);
            double bound[6]{};
            double residual[6]{};
            for (int axis = 0; axis < 6; ++axis) {
                const int component = axis / 2;
                const double sign = axis % 2 == 0 ? 1.0 : -1.0;
                Vec3d u{0, 0, 0};
                (component == 0 ? u.x : component == 1 ? u.y : u.z) = sign;
                // The vertex extremal along u (first on ties).
                std::size_t extreme = 0;
                double best = -std::numeric_limits<double>::infinity();
                for (std::size_t i = 0; i < points.size(); ++i) {
                    const double along = sign * static_cast<double>(points[i][component]);
                    if (along > best) { best = along; extreme = i; }
                }
                const Vec3d top = widen(points[extreme]);
                // Incident planes in stored order.
                std::vector<std::uint32_t> incident;
                for (std::uint32_t f = 0; f < planes.size(); ++f) {
                    const Vec3d n = widen(planes[f].normal), a = widen(planes[f].vertex);
                    const double off = n.x * (top.x - a.x) + n.y * (top.y - a.y) + n.z * (top.z - a.z);
                    if (std::abs(off) <= 1e-4) incident.push_back(f);
                }
                double bestResidual = std::numeric_limits<double>::infinity();
                double bestBound = 0.0;
                int trials = 0;
                const auto tryCombination = [&](int n, const std::uint32_t *chosen) {
                    Vec3d normals[3];
                    for (int i = 0; i < n; ++i) normals[i] = widen(planes[chosen[i]].normal);
                    double g[3][3]{}, h[3]{}, w[3]{};
                    for (int i = 0; i < n; ++i) {
                        h[i] = dotd(normals[i], u);
                        for (int j = 0; j < n; ++j) g[i][j] = dotd(normals[i], normals[j]);
                    }
                    if (!solveGram(n, g, h, w)) return;
                    for (int i = 0; i < n; ++i)
                        if (!(w[i] > 0.0) || !std::isfinite(w[i])) return;
                    Vec3d r{-u.x, -u.y, -u.z};
                    double b = 0.0, magnitude = 0.0;
                    for (int i = 0; i < n; ++i) {
                        r.x += w[i] * normals[i].x;
                        r.y += w[i] * normals[i].y;
                        r.z += w[i] * normals[i].z;
                        const Vec3d a = widen(planes[chosen[i]].vertex);
                        const double c = normals[i].x * (a.x - midd.x) + normals[i].y * (a.y - midd.y) +
                                         normals[i].z * (a.z - midd.z);
                        b += w[i] * c;
                        magnitude += std::abs(w[i] * c);
                    }
                    const double e = std::abs(r.x) + std::abs(r.y) + std::abs(r.z) + 1e-12;
                    if (e < bestResidual || (e == bestResidual && b < bestBound)) {
                        bestResidual = e;
                        bestBound = b + 1e-9 * (1.0 + magnitude);
                    }
                };
                const std::size_t count = incident.size();
                for (std::size_t i = 0; i < count && trials < 128 && bestResidual > 1e-9; ++i, ++trials) {
                    const std::uint32_t one[]{incident[i]};
                    tryCombination(1, one);
                }
                for (std::size_t i = 0; i < count && trials < 128 && bestResidual > 1e-9; ++i)
                    for (std::size_t j = i + 1; j < count && trials < 128 && bestResidual > 1e-9; ++j, ++trials) {
                        const std::uint32_t two[]{incident[i], incident[j]};
                        tryCombination(2, two);
                    }
                for (std::size_t i = 0; i < count && trials < 128 && bestResidual > 1e-9; ++i)
                    for (std::size_t j = i + 1; j < count && trials < 128 && bestResidual > 1e-9; ++j)
                        for (std::size_t k = j + 1; k < count && trials < 128 && bestResidual > 1e-9; ++k, ++trials) {
                            const std::uint32_t three[]{incident[i], incident[j], incident[k]};
                            tryCombination(3, three);
                        }
                if (!std::isfinite(bestResidual) || bestResidual > 0.25 || !std::isfinite(bestBound))
                    return false;
                bound[axis] = bestBound;
                residual[axis] = bestResidual;
            }
            double worst = 0.0, largest = 0.0;
            for (int axis = 0; axis < 6; ++axis) {
                worst = std::max(worst, residual[axis]);
                largest = std::max(largest, bound[axis]);
            }
            if (!(worst < 0.5) || !(largest > 0.0)) return false;
            const double cube = largest / (1.0 - worst);
            glm::vec3 low, high;
            for (int component = 0; component < 3; ++component) {
                const double up = bound[2 * component] + residual[2 * component] * cube;
                const double down = bound[2 * component + 1] + residual[2 * component + 1] * cube;
                high[component] = static_cast<float>(std::max<double>(up, vertexMax[component] - mid[component]));
                low[component] = static_cast<float>(std::max<double>(down, mid[component] - vertexMin[component]));
                if (!std::isfinite(high[component]) || !std::isfinite(low[component])) return false;
            }
            // Outward padding: relative tolerance on the span plus float error
            // scaled by the largest coordinate involved.
            const glm::vec3 span = vertexMax - vertexMin;
            const float scale = std::max({std::abs(vertexMin.x), std::abs(vertexMin.y), std::abs(vertexMin.z),
                                          std::abs(vertexMax.x), std::abs(vertexMax.y), std::abs(vertexMax.z)});
            const float pad = 1e-3f * std::max({span.x, span.y, span.z}) + 1e-4f + 4e-6f * scale;
            outMin = mid - low - glm::vec3{pad};
            outMax = mid + high + glm::vec3{pad};
            return true;
        }

        std::uint64_t hashPoints(const Shapes::ConvexHull &hull) {
            std::uint64_t hash = 1469598103934665603ull ^ hull.points.size();
            const auto *bytes = reinterpret_cast<const unsigned char *>(hull.points.data());
            const std::size_t count = hull.points.size() * sizeof(glm::vec3);
            for (std::size_t i = 0; i < count; ++i) hash = (hash ^ bytes[i]) * 1099511628211ull;
            return hash;
        }
    }

    HullCounters &hullCounters() noexcept {
        static HullCounters counters;
        return counters;
    }

    std::size_t CookedHull::bytes() const noexcept {
        return sizeof(CookedHull) + points.capacity() * sizeof(glm::vec3) +
               rayFaces.capacity() * sizeof(RayFace) + sweepFaces.capacity() * sizeof(SweepFace);
    }

    bool samePoints(const CookedHull &cooked, const Shapes::ConvexHull &hull) noexcept {
        return cooked.points.size() == hull.points.size() &&
               (hull.points.empty() ||
                std::memcmp(cooked.points.data(), hull.points.data(), hull.points.size() * sizeof(glm::vec3)) == 0);
    }

    std::shared_ptr<CookedHull> cookHull(const Shapes::ConvexHull &hull) {
        auto cooked = std::make_shared<CookedHull>();
        cooked->points = hull.points;
        if (!hull.points.empty()) {
            // Same extrema loop as the mass calculation in bodies.cxx.
            glm::vec3 minimum = hull.points.front();
            glm::vec3 maximum = minimum;
            for (const glm::vec3 point : hull.points) {
                minimum = glm::min(minimum, point);
                maximum = glm::max(maximum, point);
            }
            cooked->minimum = minimum;
            cooked->maximum = maximum;
            cooked->midpoint = (minimum + maximum) * 0.5f;
            cooked->halfDiagonal = glm::length(maximum - minimum) * 0.5f;
        }
        if (hull.points.size() <= CookedHull::kEagerPoints)
            ensureFaces(*cooked);
        return cooked;
    }

    void ensureFaces(CookedHull &cooked) {
        if (cooked.raysReady && cooked.sweepsReady) return;
        const auto &points = cooked.points;
        if (points.size() < 4 || points.size() > CookedHull::kMaxPoints) return;
        const auto begin = std::chrono::steady_clock::now();
        cooked.rayFaces.clear();
        cooked.sweepFaces.clear();
        std::vector<Plane> rayPlanes, sweepPlanes;
        std::uint64_t triples = 0;
        for (std::size_t i = 0; i < points.size(); ++i) {
            for (std::size_t j = i + 1; j < points.size(); ++j) {
                for (std::size_t k = j + 1; k < points.size(); ++k) {
                    ++triples;
                    // The ray and sweep paths of the reference compute this
                    // normal with the same expression; keep it verbatim.
                    glm::vec3 normal = glm::cross(points[j] - points[i], points[k] - points[i]);
                    const float length = glm::length(normal);
                    if (length < 1e-8f)
                        continue;
                    normal /= length;

                    // Ray classification: plane constant first, then side.
                    glm::vec3 rayNormal = normal;
                    {
                        const float plane = glm::dot(rayNormal, points[i]);
                        bool positive = false;
                        bool negative = false;
                        for (const glm::vec3 point : points) {
                            const float side = glm::dot(rayNormal, point) - plane;
                            positive |= side > 1e-5f;
                            negative |= side < -1e-5f;
                            if (positive && negative) break;
                        }
                        if (!(positive && negative)) {
                            if (positive)
                                rayNormal = -rayNormal;
                            cooked.rayFaces.push_back({rayNormal, points[i]});
                        }
                    }
                    // Sweep classification: sides relative to the first vertex.
                    {
                        glm::vec3 sweepNormal = normal;
                        const glm::vec3 a = points[i], b = points[j], c = points[k];
                        bool positive = false, negative = false;
                        for (const glm::vec3 vertex : points) {
                            const float side = glm::dot(sweepNormal, vertex - a);
                            positive |= side > 1e-5f;
                            negative |= side < -1e-5f;
                            if (positive && negative) break;
                        }
                        if (!(positive && negative)) {
                            if (positive)
                                sweepNormal = -sweepNormal;
                            cooked.sweepFaces.push_back({a, b, c, sweepNormal});
                        }
                    }
                }
            }
        }
        for (const RayFace &face : cooked.rayFaces) rayPlanes.push_back({face.normal, face.vertex});
        for (const SweepFace &face : cooked.sweepFaces) sweepPlanes.push_back({face.normal, face.a});
        cooked.rayBoundCertified = certifyBox(points, rayPlanes, cooked.minimum, cooked.maximum,
                                              cooked.midpoint, cooked.rayBoundMin, cooked.rayBoundMax);
        cooked.sweepBoundCertified = certifyBox(points, sweepPlanes, cooked.minimum, cooked.maximum,
                                                cooked.midpoint, cooked.sweepBoundMin, cooked.sweepBoundMax);
        cooked.raysReady = cooked.sweepsReady = true;
        auto &counters = hullCounters();
        counters.tripleClassifications.fetch_add(triples, std::memory_order_relaxed);
        counters.cooks.fetch_add(1, std::memory_order_relaxed);
        counters.coldNanoseconds.fetch_add(
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - begin).count()), std::memory_order_relaxed);
    }

    std::shared_ptr<CookedHull> HullCache::intern(const Shapes::ConvexHull &hull) {
        if (++sinceExpire_ > 512) expire();
        auto &bucket = table_[hashPoints(hull)];
        for (const auto &weak : bucket) {
            if (auto live = weak.lock(); live && samePoints(*live, hull))
                return live;
        }
        auto cooked = cookHull(hull);
        bucket.push_back(cooked);
        return cooked;
    }

    void HullCache::expire() {
        sinceExpire_ = 0;
        for (auto it = table_.begin(); it != table_.end();) {
            auto &bucket = it->second;
            std::erase_if(bucket, [](const std::weak_ptr<CookedHull> &weak) { return weak.expired(); });
            it = bucket.empty() ? table_.erase(it) : std::next(it);
        }
    }
}
