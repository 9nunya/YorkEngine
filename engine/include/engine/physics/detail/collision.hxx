#ifndef YORK_PHYSICS_COLLISION_HXX
#define YORK_PHYSICS_COLLISION_HXX

#include <cstddef>
#include <span>
#include <utility>
#include <vector>

#include "engine/physics/bodies.hxx"

namespace york::engine::physics::detail {
    struct Aabb {
        glm::vec3 minimum;
        glm::vec3 maximum;
    };

    struct Contact {
        RigidBody *a{};
        RigidBody *b{};
        glm::vec3 point{};
        // Direction from body A toward body B.
        glm::vec3 normal{};
        float penetration{};
        float friction{};
        float restitution{};
        float normalImpulse{};
        glm::vec3 frictionImpulse{};
        std::size_t colliderA{};
        std::size_t colliderB{};
        glm::vec3 localPointA{};
        glm::vec3 localPointB{};
    };

    [[nodiscard]] Aabb bounds(const Collider &collider, const PFrame &bodyPose);
    [[nodiscard]] bool overlaps(const Aabb &a, const Aabb &b);
    // Candidate pairs index the input body array and are returned in stable order.
    [[nodiscard]] std::vector<std::pair<std::size_t, std::size_t>>
    candidatePairs(const std::vector<RigidBody *> &bodies, bool useSimd = false, bool includeStaticPairs = true,
                   std::span<const std::span<const Aabb>> colliderBounds = {});
    [[nodiscard]] bool simdBroadphaseAvailable() noexcept;

    struct ShapeContact {
        glm::vec3 normal{};
        float penetration{};
        glm::vec3 point{};
    };

    // Tests geometry independently of body modes and sensor filtering.
    [[nodiscard]] bool intersect(const Collider &a, const PFrame &poseA,
                                 const Collider &b, const PFrame &poseB,
                                 ShapeContact &contact);

    // Append contacts for all eligible collider pairs in two bodies.
    void contacts(RigidBody &a, RigidBody &b, std::vector<Contact> &output,
                  std::span<const Aabb> boundsA = {}, std::span<const Aabb> boundsB = {});
}

#endif // YORK_PHYSICS_COLLISION_HXX
