#ifndef YORK_BODIES_HXX
#define YORK_BODIES_HXX

#include <cstddef>
#include <cstdint>
#include <variant>
#include <vector>

#include "engine/math/pframe.hxx"

namespace york::engine::physics {
    namespace Shapes {
        struct Sphere {
            float radius{0.5f};
        };

        struct Box {
            float length{1.0f};
            float width{1.0f};
            float height{1.0f};
        };

        // Height is the length of the cylindrical segment, along the local Y axis.
        struct Capsule {
            float radius{0.5f};
            float height{1.0f};
        };

        struct ConvexHull {
            std::vector<glm::vec3> points;
        };
    }

    using CollisionGeometry = std::variant<
        Shapes::Box, Shapes::Sphere, Shapes::Capsule, Shapes::ConvexHull>;

    enum class BodyMode : std::uint8_t {
        Static,
        Kinematic,
        Dynamic,
    };

    struct Material {
        float friction{0.5f};
        float restitution{0.0f};
    };

    struct CollisionFilter {
        std::uint32_t category{1};
        std::uint32_t mask{~std::uint32_t{0}};
        // Two colliders that share the same non-zero group never collide. Used
        // to let one figure's own parts overlap freely while still colliding
        // with everything else. Zero (the default) collides normally.
        std::uint32_t group{0};
        // Opt-in to selective self-collision within a group: when both colliders
        // of a same-group pair set this, the group no longer blocks them and the
        // category/mask decide instead (a figure whose non-adjacent parts, e.g.
        // an arm and the chest, should still collide). Default false preserves
        // the plain "same group never collides" behaviour.
        bool selfCollide{false};
        bool sensor{false};
    };

    // Whether two colliders' filters let them touch. A self-colliding
    // figure's category/mask bits describe its own bones (which of them
    // overlap at a joint), so they only apply within its group: two
    // different self-colliding figures always collide with each other.
    // Applying them across figures let one figure's torso pass through
    // another's (torso bones exempt each other) while their arms still
    // collided, so arms got trapped inside the other body.
    [[nodiscard]] inline bool filtersCollide(const CollisionFilter &a, const CollisionFilter &b) {
        const bool sameGroup = a.group != 0 && a.group == b.group;
        const bool bothSelf = a.selfCollide && b.selfCollide;
        if (sameGroup && !bothSelf)
            return false;
        if (bothSelf && !sameGroup && a.group != 0 && b.group != 0)
            return true;
        return (a.category & b.mask) != 0 && (b.category & a.mask) != 0;
    }

    struct Collider {
        CollisionGeometry geometry{Shapes::Box{}};
        PFrame localPose{};
        float density{1.0f};
        Material material{};
        CollisionFilter filter{};
    };

    struct MassProperties {
        float mass{1.0f};
        glm::vec3 center{0.0f};
    };

    struct BodyDescription {
        BodyMode mode{BodyMode::Static};
        std::vector<Collider> colliders{};
        // A positive mass overrides density-derived mass. Zero selects density.
        float mass{0.0f};
        float linearDamping{0.0f};
        float angularDamping{0.0f};
        // Selective CCD supports a single centered sphere against static colliders.
        bool continuousCollision{false};
    };

    struct RigidBody;

    // Where static friction took hold of a surface: the same spot in each
    // body's space, for up to four spots of one collider pair.
    struct Grip {
        const RigidBody *other{};
        std::size_t collider{};
        std::size_t otherCollider{};
        glm::vec3 local[4]{};
        glm::vec3 otherLocal[4]{};
        unsigned count{};
        unsigned idle{};
    };

    struct RigidBody {
        // Scratch for the simulation's wake traversals: equals the traversal generation when visited.
        std::uint32_t wakeMark{0};
        BodyMode mode{BodyMode::Static};
        PFrame worldPose{};
        glm::vec3 linearVelocity{0.0f};
        glm::vec3 angularVelocity{0.0f};
        glm::vec3 force{0.0f};
        glm::vec3 torque{0.0f};
        std::vector<Collider> colliders{};
        MassProperties massProperties{};
        glm::mat3 inverseInertiaLocal{0.0f};
        float inverseMass{0.0f};
        float linearDamping{0.0f};
        float angularDamping{0.0f};
        bool continuousCollision{false};
        // Sleeping bodies retain their pose and are woken by contact or an edit.
        bool sleeping{false};
        float sleepTime{0.0f};
        // Solver scratch: this body's position in the solver's body list for
        // the current fixed tick, so island building needs no hash lookups.
        std::uint32_t solverIndex{0};
        // Held static friction, kept across substeps and ticks.
        std::vector<Grip> grips{};
    };

    // Throws std::invalid_argument for invalid or degenerate geometry and settings.
    void validate(const Collider &collider);
    void validate(const BodyDescription &description);
    [[nodiscard]] RigidBody makeRigidBody(const BodyDescription &description, PFrame worldPose);
}

#endif // YORK_BODIES_HXX
