#version 450

// Puts the anti-aliased image on the output: optional sharpening (a
// temporal resolve softens slightly) and the sRGB encode when the output
// format does not do it in hardware.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D resolved;

layout(push_constant) uniform Present {
    // x: sharpen amount, y: film grain, z: 1 when the output needs sRGB
    // encoding, w: frame counter
    vec4 params;
} present;

#include "film_grain.glsl"

vec3 encodeSrgb(vec3 color) {
    color = max(color, vec3(0.0));
    bvec3 low = lessThanEqual(color, vec3(0.0031308));
    return mix(1.055 * pow(color, vec3(1.0 / 2.4)) - 0.055, color * 12.92, low);
}

void main() {
    vec3 c = textureLod(resolved, vUv, 0.0).rgb;
    float amount = present.params.x;
    if (amount > 0.0) {
        vec2 px = 1.0 / vec2(textureSize(resolved, 0));
        vec3 n = textureLod(resolved, vUv + vec2(0.0, -px.y), 0.0).rgb;
        vec3 s = textureLod(resolved, vUv + vec2(0.0, px.y), 0.0).rgb;
        vec3 w = textureLod(resolved, vUv + vec2(-px.x, 0.0), 0.0).rgb;
        vec3 e = textureLod(resolved, vUv + vec2(px.x, 0.0), 0.0).rgb;
        vec3 lo = min(c, min(min(n, s), min(w, e)));
        vec3 hi = max(c, max(max(n, s), max(w, e)));
        vec3 sharp = c + (c * 4.0 - n - s - w - e) * (0.25 * amount);
        c = clamp(sharp, lo, hi);   // never overshoots the neighbourhood
    }
    c = filmGrain(c, gl_FragCoord.xy, present.params.y, present.params.w);
    outColor = vec4(present.params.z > 0.5 ? encodeSrgb(c) : c, 1.0);
}
