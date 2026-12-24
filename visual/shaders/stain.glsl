// Stains (StainAtlases), set 2: what has landed on this part, kept in its
// own atlas and sampled at uv0. stainColorMap: rgb the deposit's albedo
// premultiplied by a, its coverage. stainWetMap: r how wet it is, g the share
// of coverage left once it is dry (0: it evaporates, as water does), b how far
// it clots when dry (darkens and browns), a how fast it dries. A part without
// an atlas binds 1x1 zero maps, so it is untouched.
layout(set = 2, binding = 0) uniform sampler2D stainColorMap;
layout(set = 2, binding = 1) uniform sampler2D stainWetMap;

// Lays the stain over the surface: the deposit covers the albedo by its
// coverage; a soaked surface darkens by how absorbent it is (wet cloth goes
// dark even with water, no coverage), and anything wet glistens. As it dries
// the deposit gives up the coverage its liquid does not leave behind (water
// goes, blood stays) and what stays clots: darker, browner, and dull.
void applyStain(vec2 uv, float absorbency, inout vec3 albedo, inout float roughness) {
    // The default descriptor is a 1x1 zero atlas. Real atlases start at 16.
    if (textureSize(stainColorMap, 0).x == 1) return;
    vec4 stain = texture(stainColorMap, uv);
    vec4 state = texture(stainWetMap, uv);
    float wet = state.r;
    float dryness = 1.0 - wet;
    float kept = mix(state.g, 1.0, wet);
    vec3 deposit = stain.rgb * kept;
    float coverage = stain.a * kept;
    deposit *= mix(vec3(1.0), vec3(0.42, 0.3, 0.28), state.b * dryness);
    albedo = albedo * (1.0 - coverage) + deposit;
    albedo *= mix(1.0, 0.55, wet * clamp(absorbency, 0.0, 1.0));
    roughness = mix(roughness, 0.12, wet);
    roughness = mix(roughness, 0.85, state.b * dryness * coverage);
}
