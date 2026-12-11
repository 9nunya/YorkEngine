#version 450

// Half resolution: where the sky shows (between needles, blades and
// clouds' gaps), its light near the sun; zero where anything blocks it.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

#include "cinematic.glsl"

void main() {
    vec2 texel = cinematic.extra.zw * 0.5;
    // Four depth taps: a blade thinner than a half-res pixel still blocks.
    float open = 0.0;
    for (int i = 0; i < 4; ++i) {
        vec2 offset = vec2(i & 1, i >> 1) * 2.0 - 1.0;
        open += textureLod(depth, vUv + offset * texel, 0.0).r >= 1.0 ? 0.25 : 0.0;
    }
    vec3 sky = textureLod(primary, vUv, 0.0).rgb;
    vec2 toSun = (vUv - cinematic.sun.xy) * vec2(cinematic.sun.w, 1.0);
    float glow = exp(-dot(toSun, toSun) * 9.0);
    // Clamp so the sun disc does not dominate, yet bright sky still glows.
    vec3 light = min(sky, vec3(40.0));
    outColor = vec4(light * open * glow, 1.0);
}
