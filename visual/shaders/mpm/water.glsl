// MPM solver: open water (a WaterBody) as a place liquid goes to. Needs P
// (the Params block) declared before it, like contact.glsl.
//
// Liquid that falls into a body of water is not simulated in it: the body is
// the height field that already holds that water, so the liquid under its
// surface joins it. A particle or drop whose centre is more than
// waterInfo.z under the surface's plane, over the body's footprint, and of a
// material that sinks in it (denser than the water: oil floats) leaves the
// solver as a kImpactWater record with its volume in whole spray units, and
// the engine adds exactly that to the body's volume.

bool underWater(vec3 x, uint material) {
    uint count = floatBitsToUint(P.h.waterInfo.x);
    if (count == 0u || ((floatBitsToUint(P.h.waterInfo.y) >> material) & 1u) == 0u)
        return false;
    for (uint r = 0u; r < min(count, 4u); ++r) {
        vec4 rect = P.h.waterRect[r];
        if (x.x < rect.x || x.x > rect.z || x.z < rect.y || x.z > rect.w)
            continue;
        vec4 plane = P.h.waterPlane[r];
        float level = plane.x + plane.y * (x.x - 0.5 * (rect.x + rect.z)) + plane.z * (x.z - 0.5 * (rect.y + rect.w));
        if (x.y < level - P.h.waterInfo.z)
            return true;
    }
    return false;
}
