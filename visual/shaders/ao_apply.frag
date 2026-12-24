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
    // Raw depth is linear across the screen on any plane: following the
    // surface's own slope keeps every tap on a road that runs away from the
    // camera, where a plain depth difference would throw most of them out.
    vec2 full = vec2(textureSize(depth, 0));
    vec2 pixel = 1.0 / full;
    float right = textureLod(depth, vUv + vec2(pixel.x, 0.0), 0.0).r - d;
    float left = d - textureLod(depth, vUv - vec2(pixel.x, 0.0), 0.0).r;
    float down = textureLod(depth, vUv + vec2(0.0, pixel.y), 0.0).r - d;
    float up = d - textureLod(depth, vUv - vec2(0.0, pixel.y), 0.0).r;
    vec2 slope = vec2(abs(right) < abs(left) ? right : left, abs(down) < abs(up) ? down : up);
    vec2 halfSize = vec2(textureSize(primary, 0));
    vec2 base = floor(vUv * halfSize);
    float sum = 0.0;
    float total = 0.0;
    for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x) {
            vec2 uv = (base + vec2(x, y) + 0.5) / halfSize;
            // The depth texel gtao.frag stood on for this tap.
            vec2 there = (floor(uv * full + 1.0e-3) + 0.5) / full;
            float tapDepth = textureLod(depth, there, 0.0).r;
            float onPlane = clamp(d + dot(slope, (there - vUv) * full), 0.0, 1.0);
            float gap = abs(linearDistance(tapDepth) - linearDistance(onPlane));
            float weight = 1.0 / (2.0e-3 + gap / max(centre, 0.1));
            weight *= (x == 0 && y == 0) ? 2.0 : 1.0;
            sum += textureLod(primary, uv, 0.0).r * weight;
            total += weight;
        }
    float occlusion = clamp(sum / total * cinematic.amounts.y, 0.0, 1.0);
    vec3 ambient = textureLod(secondary, vUv, 0.0).rgb;
    outColor = vec4(ambient * occlusion, 0.0);
}
