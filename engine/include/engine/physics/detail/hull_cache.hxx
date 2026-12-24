#ifndef YORK_PHYSICS_DETAIL_HULL_CACHE_HXX
#define YORK_PHYSICS_DETAIL_HULL_CACHE_HXX

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "engine/physics/bodies.hxx"

namespace york::engine::physics::detail {
    // A supporting plane of the point cloud as the ray clipper sees it: the
    // oriented unit normal and the first vertex of the triple that produced it.
    struct RayFace {
        glm::vec3 normal;
        glm::vec3 vertex;
    };

    // An accepted triangle of the point cloud as the sphere sweep sees it.
    struct SweepFace {
        glm::vec3 a, b, c;
        glm::vec3 normal;
    };

    // Immutable derived data for one convex point cloud. Everything here is a
    // pure function of the ordered point bytes, so it is shared by value.
    struct CookedHull {
        // Hulls with up to this many points are cooked eagerly; up to
        // `kMaxPoints` they are cooked on the first exact query. Larger hulls
        // keep the streaming reference path.
        static constexpr std::size_t kEagerPoints = 32;
        static constexpr std::size_t kMaxPoints = 64;

        std::vector<glm::vec3> points;
        glm::vec3 minimum{0.0f}, maximum{0.0f}, midpoint{0.0f};
        float halfDiagonal{0.0f};

        // Ray and sweep faces are built once, in the original enumeration order.
        bool raysReady{false};
        bool sweepsReady{false};
        std::vector<RayFace> rayFaces;
        std::vector<SweepFace> sweepFaces;

        // Local-space boxes that provably contain every point a query on this
        // hull can report, with outward padding. Valid only when certified.
        bool rayBoundCertified{false};
        glm::vec3 rayBoundMin{0.0f}, rayBoundMax{0.0f};
        bool sweepBoundCertified{false};
        glm::vec3 sweepBoundMin{0.0f}, sweepBoundMax{0.0f};

        std::size_t bytes() const noexcept;
    };

    // Counters for tests and profiling; relaxed, only touched on cold paths.
    struct HullCounters {
        std::atomic<std::uint64_t> tripleClassifications{0}; // triples examined (cook or reference path)
        std::atomic<std::uint64_t> cooks{0};
        std::atomic<std::uint64_t> fallbacks{0};             // exact queries that used the streaming path
        std::atomic<std::uint64_t> exactHullTests{0};        // exact hull ray or sweep evaluations
        std::atomic<std::uint64_t> prunedHullTests{0};       // rejected by certified bounds
        std::atomic<std::uint64_t> coldNanoseconds{0};
    };
    HullCounters &hullCounters() noexcept;

    // Cooks the bounds and, for at most kEagerPoints, both face lists.
    [[nodiscard]] std::shared_ptr<CookedHull> cookHull(const Shapes::ConvexHull &hull);
    // Builds the face lists and certified bounds in place (idempotent). Only
    // hulls up to kMaxPoints are ever cooked. Call on the owning thread.
    void ensureFaces(CookedHull &hull);
    // Verifies the point bytes of a cached cook against a hull.
    [[nodiscard]] bool samePoints(const CookedHull &cooked, const Shapes::ConvexHull &hull) noexcept;

    // Simulation-local interning table keyed by point count and float bits.
    // Entries are weak: dropping the last collider using a cook expires it.
    class HullCache {
    public:
        [[nodiscard]] std::shared_ptr<CookedHull> intern(const Shapes::ConvexHull &hull);
        void expire();
        [[nodiscard]] std::size_t liveEntries() const noexcept { return table_.size(); }
    private:
        std::unordered_map<std::uint64_t, std::vector<std::weak_ptr<CookedHull>>> table_;
        std::size_t sinceExpire_{0};
    };
}

#endif // YORK_PHYSICS_DETAIL_HULL_CACHE_HXX
