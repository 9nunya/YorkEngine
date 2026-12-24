#version 450

// log2 of scene luminance. Averaged down to one texel by blits, this is the
// log of the geometric mean that auto exposure adapts to.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outLog;

layout(set = 0, binding = 0) uniform sampler2D scene;

#include "finite.glsl"

void main() {
    vec3 c = finiteRadiance(texture(scene, vUv).rgb);
    float lum = dot(c, vec3(0.2126, 0.7152, 0.0722));
    outLog = vec4(log2(max(lum, 1.0e-4)), 0.0, 0.0, 1.0);
}
