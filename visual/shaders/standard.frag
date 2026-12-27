#version 450

layout(location = 0) in vec2 vUv0;
layout(location = 1) in vec2 vUv1;
layout(location = 2) in vec3 vNormalWorld;
layout(location = 3) in vec4 vTangentWorld;
layout(location = 4) in vec3 vWorldPosition;
layout(location = 6) in vec4 vColor;
layout(location = 7) flat in float vRoughnessOverride;
layout(location = 8) in vec2 vMetricUv;

#include "frame_uniforms.glsl"
#include "sky_map.glsl"

layout(set = 0, binding = 1) uniform sampler2D shadowMap;
// The sky's radiance; its mips are its blurred versions (image lighting).
layout(set = 0, binding = 2) uniform sampler2D skyMap;

#include "lighting.glsl"
#include "finite.glsl"
#include "light_probes.glsl"

// Set for draws that can have no holes (RenderPipeline::getSolidPipeline).
// A shader that may discard makes a tile-based GPU shade every surface behind
// the one in front; without it only the nearest is.
layout(constant_id = 0) const bool kSolid = false;
// What a draw's material uses, so its pipeline carries nothing else
// (RenderPipeline::getMaterialPipeline). The defaults leave it to the material.
layout(constant_id = 1) const uint kKind = 99u;   // material.unlit
layout(constant_id = 2) const bool kMarked = true; // stains or wounds
layout(constant_id = 3) const uint kMaps = 31u;   // which maps it has, by binding
layout(constant_id = 4) const bool kRelief = true; // parallax
layout(constant_id = 6) const bool kColourOnly = false; // the ambient and surface targets are not read

layout(set = 1, binding = 0) uniform sampler2D baseColorMap;
layout(set = 1, binding = 1) uniform sampler2D metallicRoughnessMap;
layout(set = 1, binding = 2) uniform sampler2D normalMap;
layout(set = 1, binding = 3) uniform sampler2D occlusionMap;
layout(set = 1, binding = 4) uniform sampler2D emissiveMap;

struct UvTransform {
    vec4 scaleOffset;
    vec4 rotation;
};

layout(set = 1, binding = 5, std140) uniform MaterialParams {
    vec4 baseColorFactor;
    vec4 emissiveFactor;
    float metallicFactor;
    float roughnessFactor;
    float normalScale;
    float occlusionStrength;
    float alphaCutoff;
    uint alphaMode;
    uint doubleSided;
    uint unlit;
    uvec4 textureTexCoordSets0;
    uvec4 textureTexCoordSets1;
    UvTransform baseColorTransform;
    UvTransform metallicRoughnessTransform;
    UvTransform normalTransform;
    UvTransform occlusionTransform;
    UvTransform emissiveTransform;
} material;

layout(push_constant) uniform ObjectTransform {
    mat4 model;
    vec4 color;  // per-object tint
    vec4 params; // x roughness override, y stain absorbency (MeshParts; other draws have no stain), z bit 0 open water,
                 // bits 1-16 the lights that do not reach it, w 1 = scenery that stays put
} objectTransform;

uint materialKind() {
    return kKind == 99u ? material.unlit : kKind;
}

#include "stain.glsl"
#include "wounds.glsl"

layout(location = 0) out vec4 fragColor;
// The image-lit (ambient) part of fragColor, for ambient occlusion to take
// away from afterwards. Ignored by passes with a single attachment.
layout(location = 1) out vec4 ambientColor;
// The surface as the screen-space reflections see it: rg the world normal
// (octahedral), b roughness, a the share of image light it reflects.
layout(location = 2) out vec4 surfaceOut;



// ---- small hashes and noise (anti-tiling, weather) ----------------------
float hash12(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

vec2 hash22(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * vec3(0.1031, 0.1030, 0.0973));
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.xx + p3.yz) * p3.zy);
}

float valueNoise(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    vec2 u = f * f * (3.0 - 2.0 * f);
    return mix(mix(hash12(i), hash12(i + vec2(1.0, 0.0)), u.x),
               mix(hash12(i + vec2(0.0, 1.0)), hash12(i + vec2(1.0, 1.0)), u.x), u.y);
}

// A point's place on the surface in world metres, the same for floors and
// walls: what the anti-tiling and wetness noise are laid along.
vec2 surfaceCoord(vec3 p) {
    return p.xz + p.yy * vec2(0.71, 1.37);
}

vec2 octEncode(vec3 n) {
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    vec2 e = n.z >= 0.0 ? n.xy : (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    return e;
}

// Raindrops landing in standing water: each cell of a jittered grid gets a
// drop now and then (more often the harder it rains), which sends out one
// damped ring. Returns the slope of the water (d height / d x, d z), from
// which the ripple normal is built. Two offset grids so rings overlap.
vec2 rainRipples(vec2 p, float time, float rain) {
    vec2 slope = vec2(0.0);
    for (int layer = 0; layer < 2; ++layer) {
        float scale = layer == 0 ? 3.1 : 4.6;
        vec2 q = p * scale + float(layer) * vec2(17.31, 9.73);
        vec2 cell = floor(q);
        vec2 local = fract(q);
        vec2 h = hash22(cell + float(layer) * 41.7);
        float rate = 1.2 + h.x * 0.8;
        float cycle = time * rate + h.y;
        float phase = fract(cycle);
        // Not every cell takes a drop every cycle: rain sets the odds.
        float alive = step(hash12(cell + floor(cycle) * 7.13 + float(layer) * 3.1), rain);
        vec2 centre = vec2(0.25) + h * 0.5;
        vec2 d = local - centre;
        float dist = length(d);
        float radius = phase * 0.42;
        float x = (dist - radius) * 26.0;
        float envelope = exp(-x * x * 0.18);
        // d/dx of sin(x) * envelope, then chain rule out to metres.
        float dprofile = (cos(x) - 0.36 * x * sin(x)) * envelope;
        float amplitude = (1.0 - phase) * (1.0 - phase) * alive * smoothstep(0.0, 0.08, phase);
        slope += dprofile * amplitude * (d / max(dist, 1.0e-4)) * 26.0 * scale * 0.0035;
    }
    return slope;
}

// Rain on scenery (ubo.weather). Damp, porous ground darkens and turns
// glossier; with more water it stands in the low places as puddles, mirror
// flat but for the drops landing in them. What the sky cannot reach stays
// dry: the baked occlusion says how much of it a point sees.
// `flatNormal` is the surface without its fine relief. Returns how much of
// the point is standing water.
float applyWetness(vec3 position, vec3 flatNormal, float occlusion, inout vec3 albedo, inout float roughness,
                   inout float metallic, inout vec3 normal) {
    float wet = ubo.weather.x * smoothstep(0.02, 0.16, occlusion);
    if (wet <= 0.0)
        return 0.0;
    // Rain falls down: walls get what runs and splashes on them.
    float up = clamp(flatNormal.y, 0.0, 1.0);
    float soak = wet * mix(0.35, 1.0, smoothstep(0.1, 0.7, up));
    // Smooth materials (paint, glass, metal) take no water in.
    float porous = clamp((roughness - 0.35) / 0.4, 0.0, 1.0) * (1.0 - metallic);
    albedo *= mix(1.0, 0.5, porous * soak);
    // The film over the ground is uneven: matte and shiny patches.
    float film = kLite ? 0.5 : valueNoise(position.xz * 1.7) * 0.6 + valueNoise(position.xz * 6.3) * 0.4;
    roughness = mix(roughness, mix(0.6, 0.3, film), soak * 0.85);
    normal = normalize(mix(normal, flatNormal, 0.35 * soak));

    float level = smoothstep(0.985, 0.998, up);
    if (level <= 0.0)
        return 0.0;
    float hollow = valueNoise(position.xz * 0.42 + 11.3) * 0.62 + valueNoise(position.xz * 1.35 + 4.1) * 0.28
                 + (kLite ? 0.05 : valueNoise(position.xz * 5.1) * 0.10);
    float edge = mix(0.95, 0.5, wet);
    float puddle = level * smoothstep(edge, edge + 0.07, hollow) * smoothstep(0.1, 0.4, wet);
    if (puddle > 0.0) {
        vec2 slope = ubo.weather.y > 0.0 ? rainRipples(position.xz, ubo.weather.z, ubo.weather.y) : vec2(0.0);
        vec3 water = normalize(vec3(-slope.x, 1.0, -slope.y));
        albedo *= mix(1.0, 0.6, puddle);
        roughness = mix(roughness, 0.045, puddle);
        metallic *= 1.0 - puddle;
        normal = normalize(mix(normal, water, puddle));
    }
    return puddle;
}

vec2 selectedUv(uint setIndex) {
    // A photographic material repeats every worldTileSize metres whatever the
    // mesh's own UVs span, so a long wall or street never stretches it.
    float tileMetres = uintBitsToFloat(material.textureTexCoordSets1.y);
    if (tileMetres > 0.0)
        return vMetricUv / tileMetres;
    return setIndex == 1u ? vUv1 : vUv0;
}

vec2 transformedUv(vec2 uv, UvTransform transformData) {
    vec2 scaled = uv * transformData.scaleOffset.xy;
    float cosine = transformData.rotation.x;
    float sine = transformData.rotation.y;
    vec2 rotated = vec2(cosine * scaled.x - sine * scaled.y,
                        sine * scaled.x + cosine * scaled.y);
    return rotated + transformData.scaleOffset.zw;
}

// Twelve points in a unit disc (Poisson), rotated per pixel.
const vec2 kPoisson[12] = vec2[](
    vec2(-0.326, -0.406), vec2(-0.840, -0.074), vec2(-0.696, 0.457), vec2(-0.203, 0.621),
    vec2(0.962, -0.195), vec2(0.473, -0.480), vec2(0.519, 0.767), vec2(0.185, -0.893),
    vec2(0.507, 0.064), vec2(0.896, 0.412), vec2(-0.322, -0.933), vec2(-0.792, -0.598));

// Parallax occlusion mapping. The height field (1 = high) lives in the normal
// map's alpha. Marches the view ray down through it in tangent space and
// returns the shift to apply, in normal-map UV units, to every map sampled
// at this fragment (the maps of one material share a transform). `T`/`B` are
// the unit directions of increasing u/v, `N` the geometric normal.
vec2 parallaxShift(vec2 uv, vec3 V, vec3 T, vec3 B, vec3 N, float reliefMetres) {
    vec3 dp1 = dFdx(vWorldPosition);
    vec3 dp2 = dFdy(vWorldPosition);
    vec2 du1 = dFdx(uv);
    vec2 du2 = dFdy(uv);
    // UV units per metre along the surface, for turning metres of relief
    // into a texture-space offset.
    float uvPerMetre = (length(du1) + length(du2)) / max(length(dp1) + length(dp2), 1.0e-6);

    vec3 viewTs = vec3(dot(V, T), dot(V, B), dot(V, N));
    // Relief is invisible head-on and at a distance: fade it out so the
    // march costs nothing where it cannot be seen.
    float fade = 1.0 - smoothstep(12.0, 30.0, length(ubo.cameraPosition.xyz - vWorldPosition));
    float viewZ = max(viewTs.z, 0.12);
    if (fade <= 0.0)
        return vec2(0.0);

    float layers = mix(40.0, 10.0, clamp(viewTs.z, 0.0, 1.0));
    float layerDepth = 1.0 / layers;
    // Offset from the top of the relief to its floor, along the view ray.
    vec2 full = (viewTs.xy / viewZ) * reliefMetres * uvPerMetre * fade;
    vec2 step = full * layerDepth;

    float depth = 0.0;
    vec2 cur = vec2(0.0);
    float height = texture(normalMap, uv).a;
    float prevDepth = 0.0;
    float prevHeight = height;
    vec2 prev = cur;
    for (int i = 0; i < 40; ++i) {
        if (float(i) >= layers || depth >= 1.0 - height)
            break;
        prev = cur;
        prevDepth = depth;
        prevHeight = height;
        cur -= step;
        depth += layerDepth;
        height = textureGrad(normalMap, uv + cur, du1, du2).a;
    }
    // Interpolate between the last sample above and the first below the floor.
    float after = (1.0 - height) - depth;
    float before = (1.0 - prevHeight) - prevDepth;
    float t = after / (after - before + 1.0e-5);
    return mix(cur, prev, clamp(t, 0.0, 1.0));
}


// ---- layered ground (material mode 4) ---------------------------------------
// A Terrain's eight ground layers (grass, dry grass, dirt, damp ground,
// scree, rock, cliff, peak) live in three atlases (base colour, normal with
// height in alpha, occlusion/roughness). The layer table rides in the
// material's UV transforms (see TerrainSurface::shaderParams). Layers blend
// by slope, the coverage baked into the vertex colour (r dry, g worn, b damp,
// a height) and each layer's own height map, and rock and cliff are
// projected from three sides so steep faces do not stretch.
float terrainParam(int slot, int layer) {
    // slot 0 tile metres, 1 triplanar flag, 2 normal strength
    vec4 a, b;
    if (slot == 0) { a = material.baseColorTransform.scaleOffset; b = material.baseColorTransform.rotation; }
    else if (slot == 1) { a = material.metallicRoughnessTransform.scaleOffset; b = material.metallicRoughnessTransform.rotation; }
    else { a = material.normalTransform.scaleOffset; b = material.normalTransform.rotation; }
    return layer < 4 ? a[layer] : b[layer - 4];
}

vec4 atlasSample(sampler2D tex, int layer, vec2 uv, vec2 dx, vec2 dy) {
    vec4 g = material.occlusionTransform.scaleOffset; // columns, rows, border share, max lod
    float inner = 1.0 - 2.0 * g.z;
    vec2 at = (vec2(float(layer % 4), float(layer / 4)) + g.z + fract(uv) * inner) / g.xy;
    vec2 scale = inner / g.xy;
    vec2 gx = dx * scale;
    vec2 gy = dy * scale;
    // Past the border's depth a coarser mip would read the next cell.
    vec2 size = vec2(textureSize(tex, 0));
    vec2 horizontal = gx * size;
    vec2 vertical = gy * size;
    float footprint2 = max(dot(horizontal, horizontal), dot(vertical, vertical));
    float maxFootprint = exp2(g.w);
    if (footprint2 > maxFootprint * maxFootprint) {
        float k = maxFootprint * inversesqrt(footprint2);
        gx *= k;
        gy *= k;
    }
    return textureGrad(tex, at, gx, gy);
}

// One layer's normal (world space) and height at this point.
vec4 terrainNormalHeight(int layer, vec3 P, vec3 dpx, vec3 dpy, vec3 Ng, vec3 tri, out vec3 worldN) {
    float tile = max(terrainParam(0, layer), 0.05);
    float strength = terrainParam(2, layer);
    if (terrainParam(1, layer) < 0.5) {
        vec2 uv = vec2(P.x, -P.z) / tile;
        vec4 s = atlasSample(normalMap, layer, uv, vec2(dpx.x, -dpx.z) / tile, vec2(dpy.x, -dpy.z) / tile);
        vec3 tn = vec3((s.xy * 2.0 - 1.0) * strength, s.z * 2.0 - 1.0);
        vec3 w = vec3(tn.xy + Ng.xz, abs(tn.z) * Ng.y);
        worldN = w.xzy;
        return vec4(worldN, s.a);
    }
    vec2 uvX = vec2(P.z, -P.y) / tile, uvY = vec2(P.x, -P.z) / tile, uvZ = vec2(P.x, -P.y) / tile;
    vec4 sx = atlasSample(normalMap, layer, uvX, vec2(dpx.z, -dpx.y) / tile, vec2(dpy.z, -dpy.y) / tile);
    vec4 sy = atlasSample(normalMap, layer, uvY, vec2(dpx.x, -dpx.z) / tile, vec2(dpy.x, -dpy.z) / tile);
    vec4 sz = atlasSample(normalMap, layer, uvZ, vec2(dpx.x, -dpx.y) / tile, vec2(dpy.x, -dpy.y) / tile);
    vec3 tx = vec3((sx.xy * 2.0 - 1.0) * strength, sx.z * 2.0 - 1.0);
    vec3 ty = vec3((sy.xy * 2.0 - 1.0) * strength, sy.z * 2.0 - 1.0);
    vec3 tz = vec3((sz.xy * 2.0 - 1.0) * strength, sz.z * 2.0 - 1.0);
    vec3 wx = vec3(tx.xy + Ng.zy, abs(tx.z) * Ng.x);
    vec3 wy = vec3(ty.xy + Ng.xz, abs(ty.z) * Ng.y);
    vec3 wz = vec3(tz.xy + Ng.xy, abs(tz.z) * Ng.z);
    worldN = normalize(wx.zyx * tri.x + wy.xzy * tri.y + wz.xyz * tri.z);
    return vec4(worldN, sx.a * tri.x + sy.a * tri.y + sz.a * tri.z);
}

// One layer's base colour and (occlusion, roughness).
void terrainColor(int layer, vec3 P, vec3 dpx, vec3 dpy, vec3 tri, float broad, out vec3 albedo, out vec2 orm) {
    float tile = max(terrainParam(0, layer), 0.05);
    if (terrainParam(1, layer) < 0.5) {
        vec2 uv = vec2(P.x, -P.z) / tile;
        vec2 gx = vec2(dpx.x, -dpx.z) / tile, gy = vec2(dpy.x, -dpy.z) / tile;
        albedo = atlasSample(baseColorMap, layer, uv, gx, gy).rgb;
        orm = atlasSample(metallicRoughnessMap, layer, uv, gx, gy).rg;
        if (broad > 0.01) {
            // The same layer at a larger scale breaks up the repeat far away.
            float k = material.occlusionTransform.rotation.z;
            vec3 far = atlasSample(baseColorMap, layer, uv * k + vec2(0.37, 0.71), gx * k, gy * k).rgb;
            albedo = mix(albedo, far, broad);
        }
        return;
    }
    vec2 uvX = vec2(P.z, -P.y) / tile, uvY = vec2(P.x, -P.z) / tile, uvZ = vec2(P.x, -P.y) / tile;
    vec2 gxX = vec2(dpx.z, -dpx.y) / tile, gyX = vec2(dpy.z, -dpy.y) / tile;
    vec2 gxY = vec2(dpx.x, -dpx.z) / tile, gyY = vec2(dpy.x, -dpy.z) / tile;
    vec2 gxZ = vec2(dpx.x, -dpx.y) / tile, gyZ = vec2(dpy.x, -dpy.y) / tile;
    albedo = atlasSample(baseColorMap, layer, uvX, gxX, gyX).rgb * tri.x +
             atlasSample(baseColorMap, layer, uvY, gxY, gyY).rgb * tri.y +
             atlasSample(baseColorMap, layer, uvZ, gxZ, gyZ).rgb * tri.z;
    orm = atlasSample(metallicRoughnessMap, layer, uvX, gxX, gyX).rg * tri.x +
          atlasSample(metallicRoughnessMap, layer, uvY, gxY, gyY).rg * tri.y +
          atlasSample(metallicRoughnessMap, layer, uvZ, gxZ, gyZ).rg * tri.z;
}

void terrainSurface(vec3 Ng, out vec3 albedo, out vec3 normal, out float roughness, out float occlusion) {
    vec3 P = vWorldPosition;
    vec3 dpx = dFdx(P);
    vec3 dpy = dFdy(P);
    vec3 tri = Ng * Ng;
    tri *= tri;
    tri /= max(tri.x + tri.y + tri.z, 1.0e-4);
    float slope = 1.0 - Ng.y;
    float flatness = 1.0 - smoothstep(0.10, 0.28, slope);
    // The baked coverage is broad; noise at a few metres and under two
    // breaks its edges into the patchy, irregular ground real fields have.
    float n1 = valueNoise(P.xz / 5.0);
    float n2 = valueNoise(P.xz / 1.7 + 11.0);
    float dry = clamp(vColor.r + (n1 - 0.5) * 0.9, 0.0, 1.0);
    float worn = clamp(vColor.g * 1.4 + (n2 - 0.5) * 0.9 - 0.2, 0.0, 1.0);
    float damp = clamp(vColor.b + (n1 - 0.5) * 0.6, 0.0, 1.0);
    float w[8];
    w[0] = flatness * (1.0 - dry) * (1.0 - worn * 0.85) * (1.0 - damp * 0.7);
    w[1] = flatness * dry * (1.0 - worn * 0.85);
    w[2] = flatness * worn + smoothstep(0.08, 0.2, slope) * (1.0 - smoothstep(0.3, 0.5, slope)) * 0.8;
    w[3] = flatness * damp * (1.0 - worn);
    w[4] = smoothstep(0.16, 0.3, slope) * (1.0 - smoothstep(0.45, 0.6, slope));
    w[5] = smoothstep(0.28, 0.42, slope);
    w[6] = smoothstep(0.5, 0.68, slope);
    w[7] = smoothstep(0.8, 0.95, vColor.a) * flatness;
    float total = 0.0;
    for (int i = 0; i < 8; ++i) total += w[i];
    if (total < 1.0e-3) { w[0] = 1.0; total = 1.0; }
    for (int i = 0; i < 8; ++i) w[i] /= total;

    // Height blend: where two layers meet, the higher one of the two
    // (stones over soil) shows through the lower.
    float depth = material.occlusionTransform.rotation.x;
    vec3 layerN[8];
    float score[8];
    float best = -1.0;
    for (int i = 0; i < 8; ++i) {
        score[i] = -1.0;
        layerN[i] = Ng;
        if (w[i] > 0.01) {
            vec4 nh = terrainNormalHeight(i, P, dpx, dpy, Ng, tri, layerN[i]);
            score[i] = w[i] + nh.w;
            best = max(best, score[i]);
        }
    }
    float fin[8];
    float sum = 0.0;
    for (int i = 0; i < 8; ++i) {
        fin[i] = score[i] < 0.0 ? 0.0 : max(score[i] - (best - depth), 0.0);
        sum += fin[i];
    }
    sum = max(sum, 1.0e-4);

    float dist = length(ubo.cameraPosition.xyz - P);
    float broad = material.occlusionTransform.rotation.w *
                  smoothstep(material.emissiveTransform.scaleOffset.x, material.emissiveTransform.scaleOffset.y, dist);
    albedo = vec3(0.0);
    vec3 nsum = vec3(0.0);
    vec2 ormSum = vec2(0.0);
    for (int i = 0; i < 8; ++i) {
        float f = fin[i] / sum;
        if (f < 0.02) continue;
        vec3 a;
        vec2 o;
        terrainColor(i, P, dpx, dpy, tri, broad, a, o);
        albedo += a * f;
        ormSum += o * f;
        nsum += layerN[i] * f;
    }
    // Brightness drifting over tens of metres keeps one material from
    // reading as one flat colour.
    float drift = valueNoise(P.xz / 37.0) * 0.65 + valueNoise(P.xz / 9.0) * 0.35;
    albedo *= 1.0 + material.occlusionTransform.rotation.y * (drift - 0.5) * 1.6;
    normal = normalize(nsum + 1.0e-5 * Ng);
    occlusion = ormSum.x;
    roughness = ormSum.y;
}

// The Low preset's light: the same lamps, sun, probes and sky, but what the
// lights bring is summed first and the surface applied once at the end, in half
// precision. An integrated GPU has few registers per pixel and falls to half
// speed when a shader needs more; the full loop in main() does.
vec3 liteLight(vec3 N, vec3 albedo, float metallic, float roughness, float occlusion, float puddle, bool skin) {
    vec3 V = normalize(ubo.cameraPosition.xyz - vWorldPosition);
    mediump float nDotV = max(dot(N, V), 0.0);
    mediump float alpha2 = roughness * roughness * roughness * roughness;
    mediump vec3 diffuse = vec3(0.0);
    mediump vec3 shine = vec3(0.0);
    // Skin is lit a little past the edge, red the most.
    mediump vec3 wrap = skin ? vec3(0.32, 0.14, 0.07) : vec3(0.0);
    float faint = uintBitsToFloat(ubo.counts.z);
    uint reaching = ((1u << ubo.counts.x) - 1u) & ~(uint(max(objectTransform.params.z, 0.0) + 0.5) >> 1);
    for (; reaching != 0u; reaching &= reaching - 1u) {
        uint index = uint(findLSB(reaching));
        LightData light = ubo.lights[index];
        vec3 L;
        float attenuation;
        if (!lightIncidence(light, vWorldPosition, L, attenuation))
            continue;
        mediump float nDotL = dot(N, L);
        if (nDotL <= -wrap.r)
            continue;
        vec3 radiance = light.colorIntensity.rgb * (light.colorIntensity.a * attenuation);
        if (max(radiance.r, max(radiance.g, radiance.b)) * (nDotL + wrap.r) <= faint)
            continue;
        vec3 facing = nDotL < 0.0 ? -N : N;
        mediump float visibility = isShadowLight(index) ? sampleShadow(vWorldPosition, abs(nDotL), facing)
            : light.spotAndShadow.w > 0.5 ? lampShadowHard(light, vWorldPosition, facing, abs(nDotL)) : 1.0;
        if (visibility <= 0.0)
            continue;
        radiance *= visibility;
        diffuse += radiance * clamp((nDotL + wrap) / (1.0 + wrap), 0.0, 1.0);
        // GGX with Smith's masking folded into one term (Karis' mobile fit).
        vec3 H = normalize(V + L);
        float nDotH = max(dot(N, H), 0.0);
        float d = nDotH * nDotH * (alpha2 - 1.0) + 1.0;
        shine += radiance * (max(nDotL, 0.0) * alpha2 / max(d * d, 1.0e-6));
    }
    vec3 diffuseColor = albedo * (1.0 - metallic);
    vec3 f0 = skin ? vec3(0.028) : mix(vec3(mix(0.04, 0.02, puddle)), albedo, metallic);
    vec2 gloss = environmentBrdf(roughness, nDotV);
    vec3 mirror = (f0 * gloss.x + gloss.y) * (skin ? 0.8 : 1.0);
    vec3 color = (diffuseColor * diffuse + mirror * shine * (0.25 * roughness + 0.25)) / kPi
               + ubo.ambientColor.rgb * diffuseColor * occlusion;
    vec3 R = reflect(-V, N);
    if (ubo.probeOrigin.w > 0.0) {
        vec3 mirrored;
        vec3 bounced = bouncedLight(vWorldPosition, N, R, mirrored);
        color += (bounced * diffuseColor + mirrored * mirror * roughness) / kPi;
    }
    if (ubo.atmosphere.w > 0.0) {
        float maxMip = float(textureQueryLevels(skyMap) - 1);
        vec3 scattered = textureLod(skyMap, skyMapUv(N), max(maxMip - 1.0, 0.0)).rgb;
        vec3 sky = scattered * diffuseColor;
        float horizon = clamp(1.0 + dot(R, N), 0.0, 1.0);
        if ((uint(max(objectTransform.params.z, 0.0) + 0.5) & 1u) != 0u)
            R.y = abs(R.y);
        // What a rough surface mirrors is as blurred as what it scatters.
        sky += (roughness > 0.6 ? scattered
                                : textureLod(skyMap, skyMapUv(R), roughness * max(maxMip - 1.0, 0.0)).rgb)
             * mirror * (horizon * horizon);
        color += sky * (ubo.atmosphere.w * occlusion);
    }
    return color;
}

void main() {
    vec3 N = normalize(vNormalWorld);
    if (!gl_FrontFacing && material.doubleSided != 0u)
        N = -N;
    vec4 baseColor;
    vec3 smoothN = N;
    float metallic;
    float roughness;
    float occlusion;
    float translucency = 0.0;
    float skinVariance = 0.0;
    vec3 emissive = vec3(0.0);
    bool skin = false;
    // Hair: its normal map holds which way the strands run over the picture
    // (cos and sin of twice the angle, so a strand's two directions are one).
    bool hair = materialKind() == 5u;
    vec3 strand = vec3(0.0);
    float strandShade = 0.5;
    if (materialKind() == 4u) {
        // A Terrain's layered ground.
        vec3 groundAlbedo, groundNormal;
        terrainSurface(N, groundAlbedo, groundNormal, roughness, occlusion);
        baseColor = vec4(groundAlbedo, 1.0) * objectTransform.color;
        N = groundNormal;
        metallic = 0.0;
        roughness = clamp(roughness, 0.04, 1.0);
        occlusion = mix(1.0, occlusion, clamp(material.occlusionStrength, 0.0, 1.0));
    } else {
    vec3 T = normalize(vTangentWorld.xyz - N * dot(N, vTangentWorld.xyz));
    vec3 B = normalize(cross(N, T)) * vTangentWorld.w;
    float uvScaleX = material.normalTransform.scaleOffset.x;
    float uvScaleY = material.normalTransform.scaleOffset.y;
    float uvCosine = material.normalTransform.rotation.x;
    float uvSine = material.normalTransform.rotation.y;
    vec3 transformedT = T * (uvCosine / max(abs(uvScaleX), 1.0e-6)) +
                       B * (uvSine / max(abs(uvScaleX), 1.0e-6)) * sign(uvScaleX);
    vec3 transformedB = T * (-uvSine / max(abs(uvScaleY), 1.0e-6)) * sign(uvScaleY) +
                       B * (uvCosine / max(abs(uvScaleY), 1.0e-6));
    T = normalize(transformedT);
    B = normalize(transformedB);

    // Parallax occlusion: one shift, found from the height in the normal
    // map's alpha, moves every map's lookup so relief self-occludes.
    vec2 normalUv = transformedUv(selectedUv(material.textureTexCoordSets0.z), material.normalTransform);
    vec2 shift = vec2(0.0);
    if (kRelief && material.emissiveFactor.w > 0.0)
        shift = parallaxShift(normalUv, normalize(ubo.cameraPosition.xyz - vWorldPosition), T, B, N,
                              material.emissiveFactor.w);

    vec2 baseColorUv = transformedUv(selectedUv(material.textureTexCoordSets0.x), material.baseColorTransform) + shift;
    baseColor = ((kMaps & 1u) != 0u ? texture(baseColorMap, baseColorUv) : vec4(1.0)) * material.baseColorFactor * objectTransform.color * vColor;
    // Averaged mips lose cut-out coverage (needles and leaves thin away
    // with distance); scaling alpha by the mip level keeps it.
    // Skin a garment covers carries a negative vertex alpha (MeshPart
    // HideUnder): cut halfway between covered and uncovered vertices, under
    // the garment's edge. Tested together with the alpha cut-out, after the
    // texture lookups (a separate early discard blew the HDR image out).
    if (!kSolid && (vColor.a < 0.0 || (material.alphaMode == 1u &&
        baseColor.a * (1.0 + max(textureQueryLod(baseColorMap, baseColorUv).x, 0.0) * 0.25) < material.alphaCutoff)))
        discard;

    // The surface before its fine relief (skin's scattered light sees this).
    smoothN = N;
    if (hair) {
        vec2 twice = texture(normalMap, normalUv + shift).xy * 2.0 - 1.0;
        float angle = 0.5 * atan(twice.y, twice.x + 1.0e-5);
        // The two shines lean to either end of the strand, so its sign must
        // not jump: up the picture, which turns over only where strands lie
        // level across it, not where they hang.
        vec2 way = vec2(cos(angle), sin(angle));
        if (way.y < 0.0)
            way = -way;
        // B turned over with N on a card's back; the strands there are the same.
        vec3 up = !gl_FrontFacing && material.doubleSided != 0u ? -B : B;
        strand = normalize(T * way.x + up * way.y);
        // No two strands lie quite alike: the picture's own light and dark
        // breaks the shine up into them.
        strandShade = dot(texture(baseColorMap, baseColorUv).rgb, vec3(0.3333));
    } else if ((kMaps & 4u) != 0u) {
        vec3 tangentNormal = texture(normalMap, normalUv + shift).xyz * 2.0 - 1.0;
        // Pores and creases finer than a pixel average out to a shorter
        // normal: they still scatter the shine (Toksvig).
        float kept = clamp(length(tangentNormal), 0.5, 1.0);
        skinVariance = (1.0 - kept) / kept;
        tangentNormal.xy *= material.normalScale;
        N = normalize(mat3(T, B, N) * tangentNormal);
    }

    vec4 metallicRoughness = vec4(1.0);
    if ((kMaps & 2u) != 0u)
        metallicRoughness = texture(metallicRoughnessMap, transformedUv(
            selectedUv(material.textureTexCoordSets0.y), material.metallicRoughnessTransform) + shift);
    metallic = clamp(material.metallicFactor * metallicRoughness.b, 0.0, 1.0);
    roughness = clamp(vRoughnessOverride >= 0.0 ? vRoughnessOverride : material.roughnessFactor * metallicRoughness.g, 0.04, 1.0);
    vec4 occlusionSample = vec4(1.0);
    if ((kMaps & 8u) != 0u)
        occlusionSample = texture(occlusionMap, transformedUv(
            selectedUv(material.textureTexCoordSets0.w), material.occlusionTransform) + shift);
    occlusion = mix(1.0, occlusionSample.r, clamp(material.occlusionStrength, 0.0, 1.0));
    // Skin: light scatters under the surface. Its occlusion map's G (flag
    // bit 1) says how thin it is: ears, fingers and nostrils glow red when
    // lit from behind.
    skin = materialKind() == 3u;
    translucency = skin
        ? ((material.textureTexCoordSets1.w & 2u) != 0u ? occlusionSample.g : 0.0)
        : 0.0;
    if ((kMaps & 16u) != 0u)
        emissive = texture(emissiveMap, transformedUv(
            selectedUv(material.textureTexCoordSets1.x), material.emissiveTransform) + shift).rgb * material.emissiveFactor.rgb;

    }

    // Skin is matte. What shines on a man is a wide, weak sheen off a surface
    // broken up by pores; blood and wet flesh, laid on below, stay glossy.
    if (skin)
        roughness = sqrt(sqrt(min(pow(mix(roughness, 1.0, 0.12), 4.0) + min(skinVariance, 0.25), 1.0)));
    if (kMarked) {
        applyWounds(vUv0, vWorldPosition, baseColor.rgb, roughness, N, occlusion);
        applyStain(vUv0, objectTransform.params.y, baseColor.rgb, roughness);
    }

    if (materialKind() == 1u) {
        // Linear HDR radiance; exposure and tonemapping happen in the post pass.
        fragColor = vec4(baseColor.rgb + emissive, baseColor.a);
        ambientColor = vec4(0.0);
        // Unlit surfaces reflect nothing: every opaque shader still writes
        // the surface target the reflection pass reads.
        surfaceOut = vec4(octEncode(N), 1.0, 0.0);
        return;
    }

    // Only scenery holds water: a moving part would swim through the pattern.
    float puddle = objectTransform.params.w > 0.5
        ? applyWetness(vWorldPosition, normalize(vNormalWorld) * (gl_FrontFacing ? 1.0 : -1.0), occlusion,
                       baseColor.rgb, roughness, metallic, N)
        : 0.0;

    if (kLite && kColourOnly && kKind != 2u) {
        fragColor = vec4(finiteRadiance(liteLight(N, baseColor.rgb, metallic, roughness, occlusion, puddle, skin) + emissive),
                         baseColor.a);
        ambientColor = vec4(0.0);
        surfaceOut = vec4(0.0);
        return;
    }

    vec3 V = normalize(ubo.cameraPosition.xyz - vWorldPosition);
    float nDotV = max(dot(N, V), 0.0);
    // Skin reflects a little less than most dielectrics (index ~1.4), and its
    // pores and creases hide a good part of that again, until something wet
    // fills them.
    float wetSkin = skin ? 1.0 - smoothstep(0.3, 0.5, roughness) : 0.0;
    float sheen = skin ? mix(0.8, 1.0, wetSkin) : 1.0;
    vec3 f0 = skin ? vec3(0.028) : mix(vec3(mix(0.04, 0.02, puddle)), baseColor.rgb, metallic);
    // Red light travels furthest under skin before it comes back out, blue
    // the least: per channel, the diffuse sees a blurrier surface and wraps
    // further past the terminator, and shadow edges bleed red.
    const vec3 kSkinBlur = vec3(0.75, 0.45, 0.2);
    const vec3 kSkinWrap = vec3(0.32, 0.14, 0.07);
    vec3 skinNr, skinNg, skinNb;
    if (skin) {
        skinNr = normalize(mix(N, smoothN, kSkinBlur.r));
        skinNg = normalize(mix(N, smoothN, kSkinBlur.g));
        skinNb = normalize(mix(N, smoothN, kSkinBlur.b));
    }
    // Hair (Kajiya and Kay, with Marschner's two shines): white off the top
    // of each strand, leaning to its root, and a wider one of the hair's own
    // colour from inside it, leaning to the tip. Wet, it clings and glistens.
    vec3 strandFirst = vec3(0.0), strandSecond = vec3(0.0);
    float wetHair = 0.0;
    if (hair) {
        wetHair = 1.0 - smoothstep(0.3, 0.8, roughness);
        float apart = strandShade - 0.5;
        strandFirst = normalize(strand + N * (0.10 + apart * 0.6));
        strandSecond = normalize(strand + N * (-0.14 + apart * 0.6));
    }
    vec3 directLighting = vec3(0.0);
    bool foliage = materialKind() == 2u;
    // What every light of this pixel shares.
    float geometryK = (roughness + 1.0) * (roughness + 1.0) / 8.0;
    float maskingV = nDotV > 1.0e-4 ? 0.25 / (nDotV * (1.0 - geometryK) + geometryK) : 0.0;
    vec3 diffuseColor = baseColor.rgb * (1.0 - metallic) / kPi;
    // Light this weak cannot be told from none. Not on a mirror, where a far
    // lamp is still a bright spot.
    float faint = roughness > 0.25 ? uintBitsToFloat(ubo.counts.z) : 0.0;
    // The sun's shadow comes first, on its own: with it and the lamps' in one
    // loop the shader needs far more registers and runs at half the speed.
    float sunVisibility = 1.0;
    if (ubo.counts.y != 0u) {
        float facing = dot(N, ubo.lights[ubo.counts.y - 1u].directionRange.xyz);
        if (facing > 0.0 || foliage || skin || hair)
            sunVisibility = sampleShadow(vWorldPosition, abs(facing), facing < 0.0 ? -N : N);
    }
    // Bits of the lights that can reach this object.
    uint reaching = ((1u << ubo.counts.x) - 1u) & ~(uint(max(objectTransform.params.z, 0.0) + 0.5) >> 1);
    for (; reaching != 0u; reaching &= reaching - 1u) {
        uint index = uint(findLSB(reaching));
        LightData light = ubo.lights[index];
        vec3 L;
        float attenuation;
        if (!lightIncidence(light, vWorldPosition, L, attenuation))
            continue;

        float rawNDotL = dot(N, L);
        float nDotL = max(rawNDotL, 0.0);
        if (nDotL <= 0.0 && !foliage && !skin && !hair)
            continue;
        vec3 radiance = light.colorIntensity.rgb * light.colorIntensity.a * attenuation;
        if (max(radiance.r, max(radiance.g, radiance.b)) * (foliage || skin || hair ? 1.0 : nDotL) <= faint)
            continue;
        // One shadow lookup serves both the lit face and, for foliage, the
        // light through it. It leans toward the light, off whichever face
        // the light is on, so a leaf never shadows itself.
        float visibility = isShadowLight(index) ? sunVisibility
            : light.spotAndShadow.w > 0.5
            ? kLite ? lampShadowHard(light, vWorldPosition, rawNDotL < 0.0 ? -N : N, abs(rawNDotL))
            : lampShadow(light, vWorldPosition, rawNDotL < 0.0 ? -N : N, abs(rawNDotL), shadowNoise() * 6.2831853)
            : 1.0;
        // Thin double-sided surfaces (leaves, needles, grass blades) let
        // light through: lit from behind they glow with their own colour,
        // most of all looking toward the light.
        // Foliage (flagged, or double-sided and alpha-masked: needles,
        // leaves, grass); a double-sided wall or cloth does not glow through.
        if (foliage) {
            float back = max(-rawNDotL, 0.0);
            float forward = pow(clamp(dot(V, -L), 0.0, 1.0), 8.0);
            float transmission = back * 0.3 + forward * 0.5 + 0.08;
            // Light through a leaf is filtered by it twice over: deeper and
            // more saturated than its surface colour.
            directLighting += baseColor.rgb * baseColor.rgb * radiance * transmission * visibility / kPi;
        }
        if (hair) {
            vec3 H = normalize(V + L);
            // Lit as a head of hair (its surface) and as single strands.
            float along = dot(strand, L);
            float round = clamp((rawNDotL + 0.35) / 1.35, 0.0, 1.0);
            float diffuse = round * mix(1.0, sqrt(max(1.0 - along * along, 0.0)), 0.5);
            float first = dot(strandFirst, H), second = dot(strandSecond, H);
            float narrow = mix(44.0, 200.0, wetHair), broad = mix(12.0, 50.0, wetHair);
            float facingLight = smoothstep(-0.1, 0.35, rawNDotL);
            float shineFirst = pow(max(1.0 - first * first, 0.0), narrow * 0.5) * mix(0.009, 0.12, wetHair);
            float shineSecond = pow(max(1.0 - second * second, 0.0), broad * 0.5) * 0.45;
            // A little comes through it, looking into the light.
            float through = pow(clamp(dot(V, -L), 0.0, 1.0), 6.0) * 0.25;
            vec3 lit = baseColor.rgb / kPi * (diffuse + through + shineSecond * facingLight)
                     + vec3(shineFirst * facingLight * strandShade * strandShade * 2.0);
            directLighting += lit * radiance * visibility * mix(1.0, occlusion, 0.7);
            continue;
        }
        if (skin) {
            vec3 nDotLc = vec3(dot(skinNr, L), dot(skinNg, L), dot(skinNb, L));
            vec3 wrapped = clamp((nDotLc + kSkinWrap) / (1.0 + kSkinWrap), 0.0, 1.0);
            vec3 shadowC = pow(vec3(max(visibility, 0.0)), vec3(0.55, 0.85, 1.0));
            // A lamp is not a point: close by, its size takes the edge off
            // both how bright it gets and how sharp its shine is.
            float away2 = light.positionType.w < 0.5 ? 1.0e6 : dot(light.positionType.xyz - vWorldPosition,
                                                                  light.positionType.xyz - vWorldPosition);
            const float kLampRadius = 0.12;
            radiance *= away2 / (away2 + kLampRadius * kLampRadius);
            // What is reflected off the top does not go in; and light that
            // wraps round to the dark side is taken from the lit one.
            float entering = 1.0 - fresnelSchlick(max(nDotL, 0.05), f0).g;
            vec3 lit = baseColor.rgb / kPi * wrapped * shadowC * (entering * 0.92);
            // Through thin parts: strongest looking into the light.
            float through = translucency * (pow(clamp(dot(V, -L), 0.0, 1.0), 4.0) * 0.7 +
                                            max(-dot(smoothN, L), 0.0) * 0.3);
            lit += baseColor.rgb * vec3(1.0, 0.3, 0.16) * through * visibility / kPi;
            if (nDotL > 0.0) {
                // Two lobes: the skin's sheen and, much weaker, a somewhat
                // tighter one from its oil.
                float lamp = 0.5 * kLampRadius * inversesqrt(max(away2, 1.0e-4));
                float wide = sqrt(min(roughness * roughness + lamp, 1.0));
                float tight = sqrt(min(roughness * roughness * 0.55 + lamp, 1.0));
                vec3 H = normalize(V + L);
                float nDotH = max(dot(N, H), 0.0);
                vec3 F = fresnelSchlick(max(dot(H, V), 0.0), f0);
                float D = mix(distributionGgx(nDotH, wide), distributionGgx(nDotH, tight), 0.15);
                float G = geometrySchlickGgx(nDotV, roughness) * geometrySchlickGgx(nDotL, roughness);
                lit += D * G * F * sheen / max(4.0 * nDotV, 1.0e-5) * visibility * mix(1.0, occlusion, 0.7);
            }
            directLighting += lit * radiance;
            continue;
        }
        if (nDotL <= 0.0)
            continue;
        vec3 H = normalize(V + L);
        float nDotH = max(dot(N, H), 0.0);
        vec3 F = fresnelSchlick(max(dot(H, V), 0.0), f0);
        // Specular times nDotL: Smith's two masking terms with the cosines
        // of the denominator divided out.
        float specular = distributionGgx(nDotH, roughness) * maskingV * nDotL /
                         (nDotL * (1.0 - geometryK) + geometryK);
        directLighting += ((vec3(1.0) - F) * diffuseColor * nDotL + F * specular) * radiance * visibility;
    }

    vec3 ambient = ubo.ambientColor.rgb * baseColor.rgb * (1.0 - metallic) * occlusion;
    if (ubo.probeOrigin.w > 0.0) {
        // Not dimmed by the baked occlusion: that is how much sky gets in,
        // and a cellar sees none of it but all of its own lamps.
        vec3 mirrored;
        vec3 bounced = bouncedLight(vWorldPosition, skin ? skinNg : N, reflect(-V, N), mirrored);
        vec2 gloss = environmentBrdf(roughness, nDotV);
        ambient += bounced / kPi * baseColor.rgb * (1.0 - metallic)
                 + mirrored / kPi * (f0 * gloss.x + gloss.y) * roughness * sheen;
    }
    // The share of what a mirror here would show that this pixel reflects,
    // for the screen-space reflections.
    float reflectionShare = 0.0;
    if (ubo.atmosphere.w > 0.0) {
        // Image lighting from the sky: a coarse mip approximates the
        // irradiance around N; reflections blur with roughness. A reflection
        // that points into the surface is hidden by it.
        float maxMip = float(textureQueryLevels(skyMap) - 1);
        vec3 irradiance = textureLod(skyMap, skyMapUv(skin ? skinNg : N), max(maxMip - 1.0, 0.0)).rgb * kPi;
        vec3 R = reflect(-V, N);
        // Open water reflects the sky only: a steep wave's reflection would
        // dip below the horizon, where the sky model paints ground.
        if ((uint(max(objectTransform.params.z, 0.0) + 0.5) & 1u) != 0u)
            R.y = abs(R.y);
        vec3 prefiltered = textureLod(skyMap, skyMapUv(R), roughness * max(maxMip - 1.0, 0.0)).rgb;
        vec2 brdf = environmentBrdf(roughness, nDotV);
        float horizon = clamp(1.0 + dot(R, N), 0.0, 1.0);
        vec3 diffuseSky = irradiance * baseColor.rgb * (1.0 - metallic) / kPi;
        vec3 specularSky = prefiltered * (f0 * brdf.x + brdf.y) * horizon * horizon * sheen;
        ambient += ubo.atmosphere.w * occlusion * (diffuseSky + specularSky);
        // One scalar channel holds the share, so the per-channel F term is
        // taken at its luminance (nearly constant for dielectrics).
        float reflectance = dot(f0 * brdf.x + brdf.y, vec3(0.2126, 0.7152, 0.0722));
        reflectionShare = max(reflectance, 0.0) * horizon * horizon * (skin ? wetSkin : hair ? 0.0 : 1.0); // (dry skin mirrors nothing)
    }
    vec3 color = ambient + directLighting + emissive;
    // Linear HDR radiance; exposure and tonemapping happen in the post pass.
    fragColor = vec4(finiteRadiance(color), baseColor.a);
    if (kColourOnly) {
        ambientColor = vec4(0.0);
        surfaceOut = vec4(0.0);
        return;
    }
    ambientColor = vec4(finiteRadiance(ambient), 1.0);
    // The surface as screen-space reflections see it: rg the world normal
    // (octahedral), b the occlusion its sky light was dimmed by in 15 steps
    // plus its roughness (times 0.96, so it never reaches the next step), a
    // the share of a reflected ray's light it sends to the eye.
    surfaceOut = vec4(octEncode(N), floor(clamp(occlusion, 0.0, 1.0) * 15.0 + 0.5) + clamp(roughness, 0.0, 1.0) * 0.96,
                      reflectionShare);
    if (!isFinite(surfaceOut))
        surfaceOut = vec4(0.0);
}
