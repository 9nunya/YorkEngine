#version 450

// A length of a trail laid on the scene, into the liquid's film image like
// its pools and marks (fluid_pool.frag, fluid_stain.frag), for the same
// composite: the opaque surface under the pixel, if it is near the line
// from A to B, holds a rounded bead of liquid as wide as the trail there.
// Lengths overlap at their ends and the deepest is kept, so a trail is one
// unbroken run. Its edges wander with the place on the trail.
layout(location = 0) flat in vec4 vA;
layout(location = 1) flat in vec4 vB;
layout(location = 2) flat in vec4 vParams;
layout(location = 0) out vec4 outFilm;

#include "frame_uniforms.glsl"
#include "screen.glsl"
#include "fluid_stain.glsl"

layout(set = 1, binding = 0) uniform sampler2D sceneDepth;
layout(push_constant) uniform Stain {
    vec4 params; // xy 1 / target size
} stain;

void main() {
    float depth = texelFetch(sceneDepth, ivec2(gl_FragCoord.xy), 0).r;
    vec3 world = worldFromDepth(gl_FragCoord.xy * stain.params.xy, depth);
    vec3 ab = vB.xyz - vA.xyz;
    float len2 = max(dot(ab, ab), 1.0e-12);
    float s = clamp(dot(world - vA.xyz, ab) / len2, 0.0, 1.0);
    vec3 off = world - (vA.xyz + ab * s);
    float d = length(off);
    float at = vParams.w + s * sqrt(len2);
    float side = dot(off, vec3(0.62, 0.35, 0.70)) > 0.0 ? 3.7 : 0.0;
    float width = mix(vA.w, vB.w, s) * (0.78 + 0.5 * stainNoise(vec2(at * 160.0, side + 2.0)) + 0.2 * (stainNoise(vec2(at * 520.0, side)) - 0.5));
    float inside = width - d;
    float pixel = max(fwidth(d), 1.0e-5);
    float cover = clamp(inside / pixel + 0.5, 0.0, 1.0);
    if (depth >= 1.0 || cover <= 0.0)
        discard;
    float x = clamp(d / max(width, 1.0e-5), 0.0, 1.0);
    float thickness = mix(vParams.x, vParams.y, s) * (0.25 + 0.75 * sqrt(max(1.0 - x * x, 0.0))) * cover;
    outFilm = vec4(thickness, thickness * vParams.z, cover, 0.0);
}
