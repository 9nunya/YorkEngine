#version 450

// The last scene pass: HDR radiance + bloom, exposed, ACES-tonemapped and
// encoded for the output image.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D hdrScene;
layout(set = 0, binding = 1) uniform sampler2D bloom;

layout(push_constant) uniform Tonemap {
    // x: exposure multiplier, y: bloom strength (0..1, a mix),
    // z: 1 when the output is UNORM and needs sRGB encoding here.
    // w: grain (only when this pass writes the final picture).
    vec4 params;
    // The film look: x its share over the plain curve, y contrast,
    // z saturation, w warmth (-1 cold .. 1 warm).
    vec4 film;
    vec4 film2; // x: frame counter, for the grain
} tonemap;

#include "film_grain.glsl"
#include "finite.glsl"

vec3 toneMapAces(vec3 color) {
    const float a = 2.51;
    const float b = 0.03;
    const float c = 2.43;
    const float d = 0.59;
    const float e = 0.14;
    return clamp((color * (a * color + b)) / (color * (c * color + d) + e), 0.0, 1.0);
}

// AgX (Troy Sobotka; the polynomial fit is Benjamin Wrensch's). Bright
// colours run out to white by losing their saturation, as film does, where
// the plain curve holds a lamp's hue until it clips into a flat patch.
vec3 toneMapFilm(vec3 color) {
    const mat3 inset = mat3(0.842479062253094, 0.0423282422610123, 0.0423756549057051,
                            0.0784335999999992, 0.878468636469772, 0.0784336,
                            0.0792237451477643, 0.0791661274605434, 0.879142973793104);
    const mat3 outset = mat3(1.19687900512017, -0.0528968517574562, -0.0529716355144438,
                             -0.0980208811401368, 1.15190312990417, -0.0980434501171241,
                             -0.0990297440797205, -0.0989611768448433, 1.15107367264116);
    const float low = -12.47393;
    const float high = 4.026069;
    // The curve is darker in the middle than the plain one: match it there.
    vec3 x = inset * (color * 1.45);
    x = (clamp(log2(max(x, vec3(1.0e-10))), low, high) - low) / (high - low);
    vec3 x2 = x * x;
    vec3 x4 = x2 * x2;
    x = 15.5 * x4 * x2 - 40.14 * x4 * x + 31.96 * x4 - 6.868 * x2 * x + 0.4298 * x2 + 0.1191 * x - 0.00232;
    // The grade, in display values: contrast about middle grey, saturation,
    // and warm lights against cool shadows.
    x = max(x, vec3(0.0));
    x = pow(x / 0.42, vec3(tonemap.film.y)) * 0.42;
    float grey = dot(x, vec3(0.2126, 0.7152, 0.0722));
    x = grey + (x - grey) * tonemap.film.z;
    x += tonemap.film.w * mix(vec3(-0.012, 0.0, 0.022), vec3(0.030, 0.006, -0.034), smoothstep(0.05, 0.6, grey))
       * smoothstep(0.0, 0.12, grey);
    x = outset * max(x, vec3(0.0));
    return pow(clamp(x, 0.0, 1.0), vec3(2.2));
}

vec3 encodeSrgb(vec3 color) {
    color = max(color, vec3(0.0));
    bvec3 low = lessThanEqual(color, vec3(0.0031308));
    return mix(1.055 * pow(color, vec3(1.0 / 2.4)) - 0.055, color * 12.92, low);
}

void main() {
    vec3 scene = finiteRadiance(texture(hdrScene, vUv).rgb);
    vec3 glow = texture(bloom, vUv).rgb;
    vec3 color = mix(scene, glow, clamp(tonemap.params.y, 0.0, 1.0)) * tonemap.params.x;
    vec3 plain = toneMapAces(color);
    color = tonemap.film.x > 0.0 ? mix(plain, toneMapFilm(color), tonemap.film.x) : plain;
    color = filmGrain(color, gl_FragCoord.xy, tonemap.params.w, tonemap.film2.x);
    // How bright it looks goes along for the edge search in aa.frag.
    outColor = vec4(tonemap.params.z > 0.5 ? encodeSrgb(color) : color, dot(sqrt(color), vec3(0.299, 0.587, 0.114)));
}
