#ifndef YORK_ENGINE_PHYSICS_HEIGHT_FIELD_HXX
#define YORK_ENGINE_PHYSICS_HEIGHT_FIELD_HXX

#include <glm/glm.hpp>

namespace york::engine::physics {
    // A ground surface the simulation collides dynamic bodies against without
    // a body of its own: a terrain heightfield. An Instance in the World that
    // implements this is picked up like any physical Instance.
    //
    // Each tick the simulation lays a thin static box on the surface's tangent
    // plane under every dynamic collider near it, so the ordinary convex
    // contact code (with friction, warm starting and sleeping) handles the
    // ground. A heightfield is smooth at limb scale, so the tangent plane is a
    // close fit under each collider.
    class HeightFieldSource {
    public:
        virtual ~HeightFieldSource() = default;
        // Ground height and upward unit normal at (x, z). False where the
        // field has no ground (outside it).
        [[nodiscard]] virtual bool sampleSurface(float x, float z, float &height, glm::vec3 &normal) const = 0;
        [[nodiscard]] virtual float surfaceFriction() const noexcept { return 0.8f; }
    };
}

#endif // YORK_ENGINE_PHYSICS_HEIGHT_FIELD_HXX
