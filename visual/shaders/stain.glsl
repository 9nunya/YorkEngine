// Stains (StainAtlases), set 2: what has landed on this part, kept in its
// own atlas and sampled at uv0. stainColorMap: rgb the deposit's albedo
// premultiplied by a, its coverage. stainWetMap: r how wet it is. A part
// without an atlas binds 1x1 zero maps, so it is untouched.
layout(set = 2, binding = 0) uniform sampler2D stainColorMap;
layout(set = 2, binding = 1) uniform sampler2D stainWetMap;

// Lays the stain over the surface: the deposit covers the albedo by its
// coverage; a soaked surface darkens by how absorbent it is (wet cloth goes
// dark even with water, no coverage), and anything wet glistens.
void applyStain(vec2 uv, float absorbency, inout vec3 albedo, inout float roughness) {
    // The default descriptor is a 1x1 zero atlas. Real atlases start at 16.
    if (textureSize(stainColorMap, 0).x == 1) return;
    vec4 stain = texture(stainColorMap, uv);
    float wet = texture(stainWetMap, uv).r;
    albedo = albedo * (1.0 - stain.a) + stain.rgb;
    albedo *= mix(1.0, 0.55, wet * clamp(absorbency, 0.0, 1.0));
    roughness = mix(roughness, 0.12, wet);
}
