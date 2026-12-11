#version 450

// Camera motion blur: each pixel's depth reprojected into last frame gives
// its screen motion; the scene is averaged along it for the shutter time.
// With a zero shutter it is a plain copy.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

#include "cinematic.glsl"

float hash(vec2 p) { return fract(sin(dot(p, vec2(12.9898, 78.233))) * 43758.5453); }

void main() {
    vec3 colour = textureLod(primary, vUv, 0.0).rgb;
    float shutter = cinematic.amounts.w;
    if (shutter <= 0.0) {
        outColor = vec4(colour, 1.0);
        return;
    }
    float d = textureLod(depth, vUv, 0.0).r;
    vec4 clip = vec4(vUv.x * 2.0 - 1.0, 1.0 - vUv.y * 2.0, d, 1.0);
    vec4 previous = cinematic.reprojection * clip;
    if (previous.w <= 1.0e-5) {
        outColor = vec4(colour, 1.0);
        return;
    }
    vec2 previousNdc = previous.xy / previous.w;
    vec2 previousUv = vec2(previousNdc.x * 0.5 + 0.5, 0.5 - previousNdc.y * 0.5);
    vec2 velocity = (vUv - previousUv) * shutter;
    // Keep it to a sensible streak; whip pans should not smear the frame.
    float length2 = length(velocity);
    if (length2 > 0.06)
        velocity *= 0.06 / length2;
    if (length(velocity / cinematic.extra.zw) < 0.75) {
        outColor = vec4(colour, 1.0);
        return;
    }
    const int samples = 8;
    float jitter = hash(gl_FragCoord.xy) - 0.5;
    vec3 sum = vec3(0.0);
    float total = 0.0;
    for (int i = 0; i < samples; ++i) {
        float t = (float(i) + 0.5 + jitter) / float(samples) - 0.5;
        vec2 uv = vUv - velocity * t;
        // Nearer things are not smeared by the motion of what is behind them.
        float tapDepth = textureLod(depth, uv, 0.0).r;
        float weight = tapDepth + 0.0005 >= d || d >= 1.0 ? 1.0 : 0.25;
        sum += textureLod(primary, uv, 0.0).rgb * weight;
        total += weight;
    }
    outColor = vec4(sum / total, 1.0);
}
