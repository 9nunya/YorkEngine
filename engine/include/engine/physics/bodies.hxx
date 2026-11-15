#ifndef YORK_BODIES_HXX
#define YORK_BODIES_HXX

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
        bool sensor{false};
    };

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

    struct RigidBody {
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
    };

    // Throws std::invalid_argument for invalid or degenerate geometry and settings.
    void validate(const Collider &collider);
    void validate(const BodyDescription &description);
    [[nodiscard]] RigidBody makeRigidBody(const BodyDescription &description, PFrame worldPose);
}

#endif // YORK_BODIES_HXX
