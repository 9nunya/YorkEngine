// Shadows of the point and spot lights: each has one tile of a 4x4 atlas
// (Renderer::recordLampShadows). Include after frame_uniforms.glsl; needs
// nothing else, so the fog can use it as well as the surfaces.

layout(set = 0, binding = 4) uniform sampler2D lampShadowMap;

// Where `worldPosition` lands in lamp tile `tile`: xy its atlas uv, z its
// depth, w its distance along the lamp's axis. False outside the tile.
bool lampProject(int tile, vec3 worldPosition, out vec4 place, out float edge) {
    vec4 clip = ubo.lampViewProj[tile] * vec4(worldPosition, 1.0);
    place = vec4(0.0);
    edge = 1.0;
    if (clip.w <= 0.02)
        return false;
    vec3 ndc = clip.xyz / clip.w;
    edge = max(abs(ndc.x), abs(ndc.y));
    if (edge >= 0.995 || ndc.z <= 0.0 || ndc.z >= 1.0)
        return false;
    vec2 uv = vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    place = vec4((uv + vec2(float(tile & 3), float(tile >> 2))) * 0.25, ndc.z, clip.w);
    return true;
}

// One tap: for the fog's march.
float lampShadowTap(LightData light, vec3 worldPosition) {
    int tile = int(light.spotAndShadow.w + 0.5) - 1;
    vec4 place;
    float edge;
    if (tile < 0 || !lampProject(tile, worldPosition, place, edge))
        return 1.0;
    float lit = step(place.z, textureLod(lampShadowMap, place.xy, 0.0).r);
    return mix(lit, 1.0, smoothstep(0.88, 0.98, edge));
}

// Soft, contact-hardening visibility of `light` from a surface. `rotation`:
// a per-pixel angle that turns the taps.
float lampShadow(LightData light, vec3 worldPosition, vec3 normal, float normalDotLight, float rotation) {
    int tile = int(light.spotAndShadow.w + 0.5) - 1;
    if (tile < 0)
        return 1.0;
    // x, y: the projection's depth terms, z: a texel's width at one metre
    // from the lamp, w: the lamp's own width (m).
    vec4 params = ubo.lampParams[tile];
    float reach = length(light.positionType.xyz - worldPosition);
    // Off the surface by about a texel, more where the light grazes it.
    float slope = sqrt(clamp(1.0 - normalDotLight * normalDotLight, 0.0, 1.0));
    vec3 p = worldPosition + normal * (params.z * reach * (0.8 + 1.8 * slope) + 0.004);
    vec4 place;
    float edge;
    if (!lampProject(tile, p, place, edge))
        return 1.0;
    float texel = 1.0 / float(textureSize(lampShadowMap, 0).x);
    vec2 low = vec2(float(tile & 3), float(tile >> 2)) * 0.25 + texel * 1.5;
    vec2 high = low + 0.25 - texel * 3.0;
    // Atlas uv per metre at one metre from the lamp.
    float perMetre = texel / params.z;
    mat2 turn = mat2(cos(rotation), sin(rotation), -sin(rotation), cos(rotation));

    // What stands between, on average, within the reach of a full penumbra.
    float search = max(params.w * perMetre / max(place.w, 0.3) * 0.5, texel * 2.0);
    const vec2 spread[4] = vec2[](vec2(0.7, 0.2), vec2(-0.3, 0.75), vec2(-0.75, -0.25), vec2(0.25, -0.7));
    float blockers = 0.0;
    float blockerDistance = 0.0;
    for (int i = 0; i < 4; ++i) {
        vec4 depths = textureGather(lampShadowMap, clamp(place.xy + turn * spread[i] * search, low, high), 0);
        vec4 blocks = vec4(lessThan(depths, vec4(place.z)));
        vec4 distances = params.y / (depths + params.x);
        blockers += dot(blocks, vec4(1.0));
        blockerDistance += dot(blocks, distances);
    }
    if (blockers < 0.5)
        return 1.0;
    float outside = smoothstep(0.88, 0.98, edge);
    // Deep in shadow, and most of a lamp-lit street is: nothing to soften.
    if (blockers > 15.5)
        return outside;
    blockerDistance /= blockers;
    float penumbra = params.w * max(place.w - blockerDistance, 0.0) / max(blockerDistance, 0.05);
    float radius = clamp(penumbra * perMetre / max(place.w, 0.05) * 0.5, texel * 1.2, texel * 24.0);

    // Vogel disc, each tap a bilinear 2x2 comparison.
    const int taps = 5;
    float size = 1.0 / texel;
    float sum = 0.0;
    for (int i = 0; i < taps; ++i) {
        float r = sqrt((float(i) + 0.5) / float(taps));
        float a = float(i) * 2.3999632 + rotation;
        vec2 uv = clamp(place.xy + vec2(cos(a), sin(a)) * r * radius, low, high);
        vec4 lit = step(vec4(place.z), textureGather(lampShadowMap, uv, 0));
        vec2 f = fract(uv * size - 0.5);
        sum += mix(mix(lit.w, lit.z, f.x), mix(lit.x, lit.y, f.x), f.y);
    }
    // A point light has one tile, along its axis: beyond it, no shadow.
    return mix(sum / float(taps), 1.0, outside);
}

// The same with one bilinear lookup: sharp edges at every distance.
float lampShadowHard(LightData light, vec3 worldPosition, vec3 normal, float normalDotLight) {
    int tile = int(light.spotAndShadow.w + 0.5) - 1;
    if (tile < 0)
        return 1.0;
    float reach = length(light.positionType.xyz - worldPosition);
    float slope = sqrt(clamp(1.0 - normalDotLight * normalDotLight, 0.0, 1.0));
    vec3 p = worldPosition + normal * (ubo.lampParams[tile].z * reach * (0.8 + 1.8 * slope) + 0.004);
    vec4 place;
    float edge;
    if (!lampProject(tile, p, place, edge))
        return 1.0;
    float size = float(textureSize(lampShadowMap, 0).x);
    vec2 low = vec2(float(tile & 3), float(tile >> 2)) * 0.25 + 1.5 / size;
    vec2 uv = clamp(place.xy, low, low + 0.25 - 3.0 / size);
    vec4 lit = step(vec4(place.z), textureGather(lampShadowMap, uv, 0));
    vec2 f = fract(uv * size - 0.5);
    return mix(mix(mix(lit.w, lit.z, f.x), mix(lit.x, lit.y, f.x), f.y), 1.0, smoothstep(0.88, 0.98, edge));
}
