#version 450

// Full resolution: takes the occluded share of each pixel's ambient light
// away from the scene (reverse-subtract blend). The half resolution
// occlusion is upsampled with depth-aware weights, so it stays inside
// edges and smooths its own noise.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

#include "cinematic.glsl"
// primary: half-res occlusion, secondary: this pass's ambient light.

void main() {
    float d = textureLod(depth, vUv, 0.0).r;
    if (d >= 1.0) {
        outColor = vec4(0.0);
        return;
    }
    float centre = linearDistance(d);
    vec2 halfTexel = cinematic.extra.zw * 2.0;
    float sum = 0.0;
    float total = 0.0;
    for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x) {
            vec2 uv = vUv + vec2(x, y) * halfTexel;
            float tapDistance = linearDistance(textureLod(depth, uv, 0.0).r);
            float weight = 1.0 / (1.0e-3 + abs(tapDistance - centre) / max(centre, 0.1));
            weight *= (x == 0 && y == 0) ? 2.0 : 1.0;
            sum += textureLod(primary, uv, 0.0).r * weight;
            total += weight;
        }
    float occlusion = clamp(sum / total * cinematic.amounts.y, 0.0, 1.0);
    vec3 ambient = textureLod(secondary, vUv, 0.0).rgb;
    outColor = vec4(ambient * occlusion, 0.0);
}
