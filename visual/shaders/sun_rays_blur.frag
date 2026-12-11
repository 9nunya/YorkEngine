#version 450

// Radial blur toward the sun (GPU Gems 3, ch. 13): occluders leave dark
// streaks, gaps leave bright shafts.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

#include "cinematic.glsl"

float hash(vec2 p) { return fract(sin(dot(p, vec2(12.9898, 78.233))) * 43758.5453); }

void main() {
    const int samples = 32;
    vec2 delta = (vUv - cinematic.sun.xy) * (clamp(cinematic.extra.y, 0.05, 1.0) / float(samples));
    vec2 uv = vUv - delta * hash(gl_FragCoord.xy);
    float decay = 0.965;
    float weight = 1.0;
    vec3 sum = vec3(0.0);
    float total = 0.0;
    for (int i = 0; i < samples; ++i) {
        sum += textureLod(primary, uv, 0.0).rgb * weight;
        total += weight;
        weight *= decay;
        uv -= delta;
    }
    outColor = vec4(sum / total, 1.0);
}
