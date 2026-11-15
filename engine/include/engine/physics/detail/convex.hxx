#ifndef YORK_PHYSICS_DETAIL_CONVEX_HXX
#define YORK_PHYSICS_DETAIL_CONVEX_HXX

#include "engine/physics/detail/collision.hxx"

namespace york::engine::physics::detail {
    // Poses are collider world poses, not body poses. Normal points from A to B.
    [[nodiscard]] bool convexContact(const CollisionGeometry &a, const PFrame &poseA,
                                     const CollisionGeometry &b, const PFrame &poseB,
                                     ShapeContact &contact);
}

#endif // YORK_PHYSICS_DETAIL_CONVEX_HXX
