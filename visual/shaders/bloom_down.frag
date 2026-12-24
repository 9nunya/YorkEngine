#version 450

// 13-tap downsample (Jimenez, "Next Generation Post Processing in Call of
// Duty: Advanced Warfare"). The first pass weights each 2x2 group by its
// inverse luminance (Karis average) so single bright texels cannot flicker
// into large blooms.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D source;

layout(push_constant) uniform Down {
    // xy: one source texel in uv, z: 1 for the Karis-averaged first pass.
    vec4 params;
} down;

#include "finite.glsl"

float luminance(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }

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
