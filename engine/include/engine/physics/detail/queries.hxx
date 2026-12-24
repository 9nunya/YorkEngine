#ifndef YORK_PHYSICS_DETAIL_QUERIES_HXX
#define YORK_PHYSICS_DETAIL_QUERIES_HXX

#include <optional>

#include "engine/physics/bodies.hxx"

namespace york::engine::physics::detail {
    struct CookedHull;

    struct RayHit {
        float distance{};
        glm::vec3 normal{};
    };

    // Direction must be normalized. Returns an exit hit for an origin inside a shape.
    [[nodiscard]] std::optional<RayHit> rayCastCollider(const Collider &collider,
        const PFrame &bodyPose, glm::vec3 origin, glm::vec3 direction, float maxDistance,
        const CookedHull *cooked = nullptr);

    // Sweeps a sphere along a normalized direction; an initial overlap returns
    // distance zero. Normals point outward from the target collider.
    [[nodiscard]] std::optional<RayHit> sweepSphereCollider(const Collider &collider,
        const PFrame &bodyPose, glm::vec3 origin, float radius,
        glm::vec3 direction, float maxDistance, const CookedHull *cooked = nullptr);
}

#endif // YORK_PHYSICS_DETAIL_QUERIES_HXX
