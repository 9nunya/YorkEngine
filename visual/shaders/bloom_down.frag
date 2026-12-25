#version 450

// 13-tap downsample (Jimenez, "Next Generation Post Processing in Call of
// Duty: Advanced Warfare"). The first pass weights each 2x2 group by its
// inverse luminance (Karis average) so single bright texels cannot flicker
// into large blooms.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D source;

layout(push_constant) uniform Down {
    // xy: one source texel in uv, z: 1 for the Karis-averaged first pass,
    // w: that pass's exposure, to know how bright a texel is to the eye.
    vec4 params;
} down;

#include "finite.glsl"

float luminance(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }

// A lamp may be hundreds of times brighter than white. Past a few times white
// it only looks like a lamp: its glow grows ever slower and then no more, or
// it lies over the whole picture as a haze.
vec3 held(vec3 c) {
    const float from = 3.0, most = 16.0;
    float seen = max(c.r, max(c.g, c.b)) * down.params.w;
    if (seen <= from)
        return c;
    return c * ((from + (most - from) * (1.0 - exp((from - seen) / (most - from)))) / seen);
}

vec3 karis(vec3 a, vec3 b, vec3 c, vec3 d) {
    float wa = 1.0 / (1.0 + luminance(a));
    float wb = 1.0 / (1.0 + luminance(b));
    float wc = 1.0 / (1.0 + luminance(c));
    float wd = 1.0 / (1.0 + luminance(d));
    return (a * wa + b * wb + c * wc + d * wd) / (wa + wb + wc + wd);
}

void main() {
    vec2 t = down.params.xy;
    // Non-finite HDR values (a NaN from a bad normal) must not spread.
    #define S(x, y) finiteRadiance(texture(source, vUv + t * vec2(x, y)).rgb)
    vec3 a = S(-2.0, -2.0), b = S(0.0, -2.0), c = S(2.0, -2.0);
    vec3 d = S(-2.0,  0.0), e = S(0.0,  0.0), f = S(2.0,  0.0);
    vec3 g = S(-2.0,  2.0), h = S(0.0,  2.0), i = S(2.0,  2.0);
    vec3 j = S(-1.0, -1.0), k = S(1.0, -1.0);
    vec3 l = S(-1.0,  1.0), m = S(1.0,  1.0);
    #undef S
    if (down.params.z > 0.5) {
        a = held(a); b = held(b); c = held(c); d = held(d); e = held(e); f = held(f); g = held(g);
        h = held(h); i = held(i); j = held(j); k = held(k); l = held(l); m = held(m);
    }

    vec3 result;
    if (down.params.z > 0.5) {
        // Five overlapping 2x2 boxes, each Karis-weighted.
        result = karis(j, k, l, m) * 0.5
               + karis(a, b, d, e) * 0.125
               + karis(b, c, e, f) * 0.125
               + karis(d, e, g, h) * 0.125
               + karis(e, f, h, i) * 0.125;
    } else {
        result = e * 0.125
               + (a + c + g + i) * 0.03125
               + (b + d + f + h) * 0.0625
               + (j + k + l + m) * 0.125;
    }
    outColor = vec4(result, 1.0);
}
