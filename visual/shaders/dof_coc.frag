#version 450

// Half resolution: the scene, and in alpha how blurred each pixel wants to
// be (the largest of its four depth taps, so edges blur outward).
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

#include "cinematic.glsl"
#include "finite.glsl"

void main() {
    vec2 texel = cinematic.extra.zw * 0.5;
    float coc = 0.0;
    for (int i = 0; i < 4; ++i) {
        vec2 offset = vec2(i & 1, i >> 1) * 2.0 - 1.0;
        coc = max(coc, circleOfConfusion(textureLod(depth, vUv + offset * texel, 0.0).r));
    }
    outColor = vec4(finiteRadiance(textureLod(primary, vUv, 0.0).rgb), coc);
}
