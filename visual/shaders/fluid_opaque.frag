#version 450

// The opaque scene's forward distance (m) per pixel, from its depth, for the
// liquid passes to test against without touching the depth buffer they write.
layout(location = 0) in vec2 vUv;
layout(location = 0) out float outDistance;

layout(set = 0, binding = 0) uniform sampler2D sceneDepth;

#include "fluid_constants.glsl"

void main() {
    float depth = texelFetch(sceneDepth, ivec2(gl_FragCoord.xy), 0).r;
    // ndc = (P22 * z + P32) / -z with z = -distance.
    outDistance = c.narrow.w / min(depth + c.narrow.z, -1.0e-7);
}
