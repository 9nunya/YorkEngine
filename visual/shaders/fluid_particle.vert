#version 450

// Every liquid particle pass (fluid renderer): one quad per drop, pulled
// from the drops' ellipsoids (the anisotropy pre-pass, FluidEllipsoid) by
// instance, no vertex attributes. The quad is the screen rectangle round the
// ellipsoid's projection; the fragment shader ray-casts the ellipsoid
// (fluid_impostor.glsl). The pass (c.motion.z) picks which drops it draws:
//   0 surface depth  every drop
//   1 thickness      every drop
//   2 sprites        the drops under c.screen.w pixels in radius
// No axis is drawn under a pixel or so, so a far drop (or a filament seen
// end on) does not flicker away between pixel centres.
#include "frame_uniforms.glsl"
#include "fluid_constants.glsl"

struct FluidEllipsoid {
    vec4 centreRadius; // smoothed world centre (m), the drop's radius (m)
    vec4 axes[3];      // unit direction, w semi-axis length (m)
};
layout(std430, set = 1, binding = 1) readonly buffer Ellipsoids {
    FluidEllipsoid ellipsoids[];
};

#include "fluid_ellipsoid_quad.glsl"

void main() {
    FluidEllipsoid e = ellipsoids[gl_InstanceIndex];
    float radius = e.centreRadius.w;
    vec3 center = (ubo.view * vec4(e.centreRadius.xyz, 1.0)).xyz;
    float forward = -center.z;
    int pass = int(c.motion.z + 0.5);
    mat3 toView = mat3(ubo.view);
    vec3 axis[3];
    vec3 len;
    for (int k = 0; k < 3; ++k) {
        axis[k] = toView * e.axes[k].xyz;
        len[k] = e.axes[k].w;
    }
    float longest = max(len.x, max(len.y, len.z));
    // By its own radius, as the composite decides which drops it leaves to
    // the sprites (a far streak is small however long it is).
    bool small = radius * c.screen.z / max(forward, 1.0e-4) < c.screen.w;
    if (forward <= 1.0e-3 || radius <= 0.0 || longest <= 0.0 || (pass == 2 && !small)) {
        // Outside the clip volume: the whole quad is dropped.
        gl_Position = vec4(0.0, 0.0, -1.0, 1.0);
        return;
    }
    emitEllipsoidQuad(e.centreRadius.xyz, center, forward, axis, len);
}
