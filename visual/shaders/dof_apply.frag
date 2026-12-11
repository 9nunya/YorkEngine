#version 450

// Full resolution: the sharp scene where in focus, the blurred one out of it.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

#include "cinematic.glsl"

void main() {
    vec3 sharp = textureLod(primary, vUv, 0.0).rgb;
    vec4 blurred = textureLod(secondary, vUv, 0.0);
    float coc = circleOfConfusion(textureLod(depth, vUv, 0.0).r);
    // A blurred neighbour in front can cover a sharp pixel behind it.
    float amount = smoothstep(0.02, 0.25, max(coc, blurred.a * 0.8));
    outColor = vec4(mix(sharp, blurred.rgb, amount), 1.0);
}
