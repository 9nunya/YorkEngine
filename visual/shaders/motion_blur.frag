#version 450

// Motion blur of a camera's shutter. Each pixel's motion is its own part's
// (the velocity image) or, on scenery, the camera's: its depth reprojected
// into last frame. The fastest motion nearby decides the direction, so a
// fist smears past its own outline over what is behind it, and what stands
// still beside it stays sharp. With a zero shutter it is a plain copy.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

#include "cinematic.glsl"
layout(set = 0, binding = 3) uniform sampler2D velocityMap;

// Uv travelled while the shutter is open, no more than a sensible streak:
// whip pans should not smear the frame.
vec2 motionAt(vec2 uv, float d) {
    vec2 moved = textureLod(velocityMap, uv, 0.0).rg;
    if (moved.x > 100.0) {
        vec4 previous = cinematic.reprojection * vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d, 1.0);
        if (previous.w <= 1.0e-5)
            return vec2(0.0);
        vec2 ndc = previous.xy / previous.w;
        moved = uv - vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    }
    moved *= cinematic.amounts.w;
    float size = length(moved);
    return size > 0.06 ? moved * (0.06 / size) : moved;
}

void main() {
    vec3 colour = textureLod(primary, vUv, 0.0).rgb;
    outColor = vec4(colour, 1.0);
    if (cinematic.amounts.w <= 0.0)
        return;
    vec2 pixels = 1.0 / cinematic.extra.zw;
    float d = textureLod(depth, vUv, 0.0).r;
    vec2 own = motionAt(vUv, d);
    float jitter = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));

    // The fastest part whose streak could reach this pixel.
    vec2 fastest = own;
    float speed = length(own * pixels);
    // Dithered, so the blocks' edges do not show.
    vec2 block = 1.0 / vec2(textureSize(secondary, 0));
    vec2 nearby = textureLod(secondary, vUv + (vec2(jitter, fract(jitter * 7.13)) - 0.5) * block, 0.0).rg
                * cinematic.amounts.w;
    float reach = length(nearby);
    if (reach > 0.06)
        nearby *= 0.06 / reach;
    if (length(nearby * pixels) > speed) {
        speed = length(nearby * pixels);
        fastest = nearby;
    }
    if (speed < 0.75)
        return;

    float here = d >= 1.0 ? 1.0e6 : linearDistance(d);
    float ownSpeed = length(own * pixels);
    const int samples = 12;
    // The pixel itself counts for as much as it stays put.
    float total = 1.0 / float(samples) + 1.0 / (1.0 + ownSpeed);
    vec3 sum = colour * total;
    for (int i = 0; i < samples; ++i) {
        float t = (float(i) + jitter) / float(samples) - 0.5;
        vec2 uv = vUv + fastest * t;
        float tapDepth = textureLod(depth, uv, 0.0).r;
        float there = tapDepth >= 1.0 ? 1.0e6 : linearDistance(tapDepth);
        float away = abs(t) * speed;
        // In front: it is over this pixel if its own streak is long enough.
        // Behind: it shows through if this pixel's part streaks clear of it.
        float front = clamp((here - there) / (0.02 * min(here, there) + 0.05) + 1.0, 0.0, 1.0);
        float tapSpeed = length(motionAt(uv, tapDepth) * pixels);
        float covers = clamp(tapSpeed * 0.5 - away + 1.0, 0.0, 1.0);
        float reveals = clamp(ownSpeed * 0.5 - away + 1.0, 0.0, 1.0);
        float weight = front * covers + (1.0 - front) * reveals;
        sum += textureLod(primary, uv, 0.0).rgb * weight;
        total += weight;
    }
    outColor = vec4(sum / total, 1.0);
}
