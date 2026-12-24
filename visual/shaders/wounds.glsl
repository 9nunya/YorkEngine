// Wounds (WoundAtlases), set 3: images laid on this part's surface, sampled at
// uv0. woundFilterMap: rgb the light the surface still gives back (it
// multiplies the albedo, so pores and tint stay), a the height, 0.5 flat.
// woundFleshMap: rgb what covers the surface (premultiplied), a how it
// glistens. A part without wounds binds 1x1 maps and is untouched.
layout(set = 3, binding = 0) uniform sampler2D woundFilterMap;
layout(set = 3, binding = 1) uniform sampler2D woundFleshMap;

// Metres of height one unit of the height channel stands for (WoundAtlases).
const float kWoundHeight = 0.016;

void applyWounds(vec2 uv, vec3 worldPosition, inout vec3 albedo, inout float roughness, inout vec3 N,
                 inout float occlusion) {
    float size = float(textureSize(woundFilterMap, 0).x);
    if (size == 1.0) return;
    // Outside the branch below: derivatives need every pixel of the quad.
    vec2 uvX = dFdx(uv), uvY = dFdy(uv);
    vec3 pX = dFdx(worldPosition), pY = dFdy(worldPosition);
    float lod = max(0.0, log2(max(length(uvX), length(uvY)) * size));
    vec4 light = textureLod(woundFilterMap, uv, lod);
    vec4 flesh = textureLod(woundFleshMap, uv, lod);
    if (light.r + light.g + light.b > 2.995 && flesh.a < 0.002 && abs(light.a - 0.5) < 0.003) return;
    albedo = albedo * light.rgb + flesh.rgb;
    roughness = mix(roughness, 0.2, flesh.a);
    // Down in a hole nothing shines and little of the sky gets in.
    float pit = smoothstep(0.42, 0.2, light.a) * (1.0 - flesh.a);
    roughness = mix(roughness, 1.0, pit);
    occlusion *= 1.0 - 0.95 * pit;
    // Relief, straight from the height's slope across the screen (no tangent
    // frame needed: Mikkelsen, "Bump Mapping Unparametrized Surfaces").
    float e = exp2(lod) / size;
    vec2 slope = vec2(textureLod(woundFilterMap, uv + vec2(e, 0.0), lod).a - textureLod(woundFilterMap, uv - vec2(e, 0.0), lod).a,
                      textureLod(woundFilterMap, uv + vec2(0.0, e), lod).a - textureLod(woundFilterMap, uv - vec2(0.0, e), lod).a)
        * kWoundHeight / (2.0 * e);
    vec3 r1 = cross(pY, N), r2 = cross(N, pX);
    float det = dot(pX, r1);
    vec3 bent = abs(det) * N - sign(det) * (dot(slope, uvX) * r1 + dot(slope, uvY) * r2);
    if (dot(bent, bent) > 1.0e-20) N = normalize(bent);
}
