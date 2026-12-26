// The nearest surface to a point (fluid/mpm_solver.hxx): the container's
// walls and the frame's colliders. The including kernel declares the Params
// block P. Shared by g2p.comp (the bulk) and spray_step.comp (the spray).

#include "mpm/hull.glsl"

// The surface (wall or collider) nearest to `x`: its distance, outward
// normal, velocity, friction, stickiness, and id (kEmpty for walls).
struct Contact {
    float distance;
    vec3 normal;
    vec3 velocity;
    float friction;
    float stick;
    uint id;
};

// With MPM_NEARBY only the colliders in `near` (a bit each) are looked at:
// p2g.comp finds, once a frame, those each particle can reach in it.
#ifdef MPM_NEARBY
Contact nearestSurface(vec3 x, float range, uvec4 near) {
#else
Contact nearestSurface(vec3 x, float range) {
#endif
    Contact best = Contact(1.0e30, vec3(0.0, 1.0, 0.0), vec3(0.0), 0.0, 0.0, kEmpty);
    for (uint wall = 0u; wall < 6u; ++wall) {
        if ((P.h.counts.y & (1u << wall)) == 0u)
            continue;
        vec3 n;
        float d = wallDistance(P.h, wall, x, n);
        if (d < best.distance)
            best = Contact(d, n, vec3(0.0), P.h.boxMin.w, P.h.boxMax.w, kEmpty);
    }
#ifdef MPM_NEARBY
    for (uint word = 0u; word < 4u; ++word)
    for (uint left = near[word]; left != 0u; left &= left - 1u) {
        uint c = word * 32u + uint(findLSB(left));
#else
    for (uint c = 0u; c < P.h.counts.x; ++c) {
#endif
        if (!colliderInRange(P.colliders[c].position, x, min(range, best.distance)))
            continue;
        Collider collider = P.colliders[c];
        vec3 n;
        float d = colliderSurface(collider, x, n);
        if (d < best.distance)
            best = Contact(d, n, colliderVelocityAt(collider, x), collider.extents.w, collider.velocity.w, c);
    }
    return best;
}
