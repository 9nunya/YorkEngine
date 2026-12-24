// A collider's signed distance, hulls included (fluid/mpm_solver.hxx
// ColliderShape::Hull). The including kernel declares the Params block P.
//
// A hull's faces are planes (xyz unit normal, w offset in the collider's own
// frame) held after the collider entries of P.colliders, five to an entry
// (a GpuCollider's first five vec4s): plane k is entry sizes.w + k / 5, slot
// k % 5. A collider's meta.z is its first plane and meta.w how many it has.
// The distance is the largest of the point's distances over the planes:
// exact inside and out along a face, a little short past an edge or corner
// (never beyond it), which only lets liquid touch the surface a hair early.
vec4 hullPlane(uint k) {
    uint entry = P.h.sizes.w + k / 5u;
    uint slot = k % 5u;
    if (slot == 0u)
        return P.colliders[entry].position;
    if (slot == 1u)
        return P.colliders[entry].rotation;
    if (slot == 2u)
        return P.colliders[entry].extents;
    if (slot == 3u)
        return P.colliders[entry].velocity;
    return P.colliders[entry].angular;
}

float colliderSurface(Collider c, vec3 x, out vec3 normal) {
    if (c.meta.x != 4u)
        return colliderDistance(c, x, normal);
    vec4 inverse = vec4(-c.rotation.xyz, c.rotation.w);
    vec3 p = quatRotate(inverse, x - c.position.xyz);
    float best = -1.0e30;
    vec3 n = vec3(0.0, 1.0, 0.0);
    for (uint k = 0u; k < c.meta.w; ++k) {
        vec4 plane = hullPlane(c.meta.z + k);
        float d = dot(plane.xyz, p) - plane.w;
        if (d > best) {
            best = d;
            n = plane.xyz;
        }
    }
    normal = quatRotate(c.rotation, n);
    return best;
}
