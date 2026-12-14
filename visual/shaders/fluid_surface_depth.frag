#version 450

// The nearest liquid surface per pixel (pass 0 of fluid_particle.vert): each
// drop's ellipsoid writes its front's real depth, so the depth test keeps
// the nearest, and its forward distance (m) into the target's red, the drop's
// narrowest half-width across the screen (m) into its green (the filter
// keeps a thin drop thin). Drops behind the opaque scene are dropped.
#include "frame_uniforms.glsl"
#include "fluid_impostor.glsl"

layout(set = 2, binding = 0) uniform sampler2D opaqueDistance;

layout(location = 0) out vec2 outSurface;

void main() {
    float front, back;
    vec3 normal;
    if (!impostorHit(front, back, normal))
        discard;
    if (front >= texelFetch(opaqueDistance, ivec2(gl_FragCoord.xy), 0).r)
        discard;
    gl_FragDepth = depthAtDistance(max(front, 1.0e-3));
    outSurface = vec2(front, vWidth);
}
