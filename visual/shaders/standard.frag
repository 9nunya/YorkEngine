#version 450

layout(location = 0) in vec2 vUv0;
layout(location = 1) in vec2 vUv1;
layout(location = 2) in vec3 vNormalWorld;
layout(location = 3) in vec4 vTangentWorld;
layout(location = 4) in vec3 vWorldPosition;
layout(location = 5) in vec4 vLightSpacePos;
layout(location = 6) in vec4 vColor;
layout(location = 7) flat in float vRoughnessOverride;
layout(location = 8) in vec2 vMetricUv;

#include "frame_uniforms.glsl"
#include "sky_map.glsl"

layout(set = 0, binding = 1) uniform sampler2D shadowMap;
// The sky's radiance; its mips are its blurred versions (image lighting).
layout(set = 0, binding = 2) uniform sampler2D skyMap;
// Standing water the weather has collected around the camera: r depth (m),
// g height of the surface it lies on, b damp coverage, a 1 on a surface.
layout(set = 0, binding = 3) uniform sampler2D puddleMap;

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
    vec4 color; // per-object tint
} objectTransform;

layout(location = 0) out vec4 fragColor;
// The image-lit (ambient) part of fragColor, for ambient occlusion to take
// away from afterwards. Ignored by passes with a single attachment.
layout(location = 1) out vec4 ambientColor;
// The surface as the screen-space reflections see it: rg the world normal
// (octahedral), b roughness, a the share of image light it reflects.
layout(location = 2) out vec4 surfaceOut;

const float kPi = 3.14159265359;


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

float distributionGgx(float nDotH, float roughness) {
    float alpha = roughness * roughness;
    float alphaSquared = alpha * alpha;
    float denominator = nDotH * nDotH * (alphaSquared - 1.0) + 1.0;
    return alphaSquared / max(kPi * denominator * denominator, 1.0e-6);
}

float geometrySchlickGgx(float nDotDirection, float roughness) {
    float k = (roughness + 1.0) * (roughness + 1.0) / 8.0;
    return nDotDirection / max(nDotDirection * (1.0 - k) + k, 1.0e-6);
}

vec3 fresnelSchlick(float cosTheta, vec3 f0) {
    return f0 + (1.0 - f0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

// Karis' analytic fit of the split-sum environment BRDF.
vec2 environmentBrdf(float roughness, float nDotV) {
    const vec4 c0 = vec4(-1.0, -0.0275, -0.572, 0.022);
    const vec4 c1 = vec4(1.0, 0.0425, 1.04, -0.04);
    vec4 r = roughness * c0 + c1;
    float a004 = min(r.x * r.x, exp2(-9.28 * nDotV)) * r.x + r.y;
    return vec2(-1.04, 1.04) * a004 + r.zw;
}

// Twelve points in a unit disc (Poisson), rotated per pixel.
const vec2 kPoisson[12] = vec2[](
    vec2(-0.326, -0.406), vec2(-0.840, -0.074), vec2(-0.696, 0.457), vec2(-0.203, 0.621),
    vec2(0.962, -0.195), vec2(0.473, -0.480), vec2(0.519, 0.767), vec2(0.185, -0.893),
    vec2(0.507, 0.064), vec2(0.896, 0.412), vec2(-0.322, -0.933), vec2(-0.792, -0.598));

// Four of those, one from each quadrant, for the shadow filter.
const vec2 kPoisson4[4] = vec2[](
    vec2(-0.840, -0.074), vec2(0.185, -0.893), vec2(0.962, -0.195), vec2(-0.203, 0.621));

float shadowNoise() {
    return fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
}

// Visibility from cascade `c`, or -1 when the point is outside it.
float cascadeShadow(int c, float normalDotLight, vec3 normal, float rotation) {
    float texelWorld = ubo.cascadeParams[c].x;
    // Normal offset: pushed off the surface by about a texel and a half so
    // it never compares against its own rasterized depth.
    vec3 offset = normal * texelWorld * 1.5 * (1.0 - 0.5 * normalDotLight);
    vec4 lightSpace = ubo.cascadeViewProj[c] * vec4(vWorldPosition + offset, 1.0);
    vec3 ndc = lightSpace.xyz / lightSpace.w;
    if (ndc.z < 0.0 || ndc.z > 1.0 || any(greaterThan(abs(ndc.xy), vec2(0.97))))
        return -1.0;
    vec2 uv = vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    float referenceDepth = ndc.z - 0.00005;
    // A penumbra about 6 cm wide however fine the cascade, but never
    // under a texel and a half.
    vec2 atlasSize = vec2(textureSize(shadowMap, 0));
    vec2 atlasTexel = 1.0 / atlasSize;
    float radiusTexels = clamp(0.06 / texelWorld, 1.5, 6.0);
    float s = sin(rotation), co = cos(rotation);
    mat2 spin = mat2(co, s, -s, co);
    // Four rotated taps, one per quadrant of the disc, each a gathered 2x2
    // of depths compared and blended bilinearly: 16 comparisons in four
    // fetches. The per-pixel rotation spreads them so the penumbra stays
    // smooth at half the cost of eight.
    float sum = 0.0;
    vec2 inset = atlasTexel * 2.0;
    for (int i = 0; i < 4; ++i) {
        vec2 tap = clamp(uv + spin * kPoisson4[i] * radiusTexels * atlasTexel * 2.0, inset, vec2(1.0) - inset);
        vec2 atlas = shadowAtlasUv(c, tap);
        vec4 depths = textureGather(shadowMap, atlas, 0);
        vec4 lit = step(vec4(referenceDepth), depths);
        vec2 f = fract(atlas * atlasSize - 0.5);
        sum += mix(mix(lit.w, lit.z, f.x), mix(lit.x, lit.y, f.x), f.y);
    }
    return sum / 4.0;
}

float sampleShadow(float normalDotLight, vec3 normal) {
    if (ubo.counts.y == 0u)
        return 1.0;
    float rotation = shadowNoise() * 6.2831853;
    // The sharpest cascade that holds the point; near its edge, fade into
    // the next one so the change of resolution does not show as a line.
    for (int c = 0; c < 4; ++c) {
        float visibility = cascadeShadow(c, normalDotLight, normal, rotation);
        if (visibility < 0.0)
            continue;
        vec4 lightSpace = ubo.cascadeViewProj[c] * vec4(vWorldPosition, 1.0);
        float edge = max(abs(lightSpace.x), abs(lightSpace.y));
        float blend = smoothstep(0.8, 0.95, edge);
        if (blend > 0.0 && c < 3) {
            float next = cascadeShadow(c + 1, normalDotLight, normal, rotation);
            if (next >= 0.0)
                visibility = mix(visibility, next, blend);
        }
        if (c == 3)
            // Past the last cascade the shadow fades out rather than ending.
            visibility = mix(visibility, 1.0, smoothstep(0.85, 0.97, edge));
        return visibility;
    }
    return 1.0;
}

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
    float lod = log2(max(max(length(gx * size), length(gy * size)), 1.0e-6));
    if (lod > g.w) {
        float k = exp2(g.w - lod);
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
    vec3 tri = pow(abs(Ng), vec3(4.0));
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
    vec3 emissive = vec3(0.0);
    bool skin = false;
    if (material.unlit == 4u) {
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
    if (material.emissiveFactor.w > 0.0)
        shift = parallaxShift(normalUv, normalize(ubo.cameraPosition.xyz - vWorldPosition), T, B, N,
                              material.emissiveFactor.w);

    vec2 baseColorUv = transformedUv(selectedUv(material.textureTexCoordSets0.x), material.baseColorTransform) + shift;
    baseColor = texture(baseColorMap, baseColorUv) * material.baseColorFactor * objectTransform.color * vColor;
    // Averaged mips lose cut-out coverage (needles and leaves thin away
    // with distance); scaling alpha by the mip level keeps it.
    // Skin a garment covers carries a negative vertex alpha (MeshPart
    // HideUnder): cut halfway between covered and uncovered vertices, under
    // the garment's edge. Tested together with the alpha cut-out, after the
    // texture lookups (a separate early discard blew the HDR image out).
    if (vColor.a < 0.0 || (material.alphaMode == 1u &&
        baseColor.a * (1.0 + max(textureQueryLod(baseColorMap, baseColorUv).x, 0.0) * 0.25) < material.alphaCutoff))
        discard;

    vec3 tangentNormal = texture(normalMap, normalUv + shift).xyz * 2.0 - 1.0;
    tangentNormal.xy *= material.normalScale;
    // The surface before its fine relief (skin's scattered light sees this).
    smoothN = N;
    N = normalize(mat3(T, B, N) * tangentNormal);

    vec4 metallicRoughness = texture(metallicRoughnessMap, transformedUv(
        selectedUv(material.textureTexCoordSets0.y), material.metallicRoughnessTransform) + shift);
    metallic = clamp(material.metallicFactor * metallicRoughness.b, 0.0, 1.0);
    roughness = clamp(vRoughnessOverride >= 0.0 ? vRoughnessOverride : material.roughnessFactor * metallicRoughness.g, 0.04, 1.0);
    vec4 occlusionSample = texture(occlusionMap, transformedUv(
        selectedUv(material.textureTexCoordSets0.w), material.occlusionTransform) + shift);
    occlusion = mix(1.0, occlusionSample.r, clamp(material.occlusionStrength, 0.0, 1.0));
    // Skin: light scatters under the surface. Its occlusion map's G (flag
    // bit 1) says how thin it is: ears, fingers and nostrils glow red when
    // lit from behind.
    skin = material.unlit == 3u;
    translucency = skin
        ? ((material.textureTexCoordSets1.w & 2u) != 0u ? occlusionSample.g : 0.0)
        : 0.0;
    emissive = texture(emissiveMap, transformedUv(
        selectedUv(material.textureTexCoordSets1.x), material.emissiveTransform) + shift).rgb * material.emissiveFactor.rgb;

    }

    if (material.unlit == 1u) {
        // Linear HDR radiance; exposure and tonemapping happen in the post pass.
        fragColor = vec4(baseColor.rgb + emissive, baseColor.a);
        ambientColor = vec4(0.0);
        // Unlit surfaces reflect nothing: every opaque shader still writes
        // the surface target the reflection pass reads.
        surfaceOut = vec4(octEncode(N), 1.0, 0.0);
        return;
    }

    vec3 V = normalize(ubo.cameraPosition.xyz - vWorldPosition);
    float nDotV = max(dot(N, V), 0.0);
    // Skin reflects a little less than most dielectrics (index ~1.4).
    vec3 f0 = skin ? vec3(0.028) : mix(vec3(0.04), baseColor.rgb, metallic);
    // Red light travels furthest under skin before it comes back out, blue
    // the least: per channel, the diffuse sees a blurrier surface and wraps
    // further past the terminator, and shadow edges bleed red.
    const vec3 kSkinBlur = vec3(0.75, 0.45, 0.2);
    const vec3 kSkinWrap = vec3(0.45, 0.2, 0.1);
    vec3 skinNr = normalize(mix(N, smoothN, kSkinBlur.r));
    vec3 skinNg = normalize(mix(N, smoothN, kSkinBlur.g));
    vec3 skinNb = normalize(mix(N, smoothN, kSkinBlur.b));
    vec3 directLighting = vec3(0.0);
    for (uint index = 0u; index < ubo.counts.x; ++index) {
        LightData light = ubo.lights[index];
        uint lightType = uint(max(light.positionType.w, 0.0) + 0.5);
        vec3 L;
        float attenuation = 1.0;
        if (lightType == 0u) {
            L = normalize(light.directionRange.xyz);
        } else {
            vec3 toLight = light.positionType.xyz - vWorldPosition;
            float distanceToLight = length(toLight);
            if (distanceToLight <= 1.0e-5)
                continue;
            L = toLight / distanceToLight;
            attenuation = 1.0 / max(distanceToLight * distanceToLight, 0.01);
            float range = light.directionRange.w;
            if (range > 0.0) {
                float rangeFade = clamp(1.0 - distanceToLight / range, 0.0, 1.0);
                attenuation *= rangeFade * rangeFade;
            }
            if (lightType == 2u) {
                float coneCos = dot(normalize(vWorldPosition - light.positionType.xyz),
                                    normalize(light.directionRange.xyz));
                attenuation *= smoothstep(light.spotAndShadow.y, light.spotAndShadow.x, coneCos);
            }
        }

        float rawNDotL = dot(N, L);
        float nDotL = max(rawNDotL, 0.0);
        bool shadowLight = ubo.counts.y != 0u && index == ubo.counts.y - 1u;
        bool foliage = material.unlit == 2u;
        if (nDotL <= 0.0 && !foliage && !skin)
            continue;
        // One shadow lookup serves both the lit face and, for foliage, the
        // light through it. It leans toward the light, off whichever face
        // the light is on, so a leaf never shadows itself.
        float visibility = shadowLight ? sampleShadow(abs(rawNDotL), rawNDotL < 0.0 ? -N : N) : 1.0;
        // Thin double-sided surfaces (leaves, needles, grass blades) let
        // light through: lit from behind they glow with their own colour,
        // most of all looking toward the light.
        // Foliage (flagged, or double-sided and alpha-masked: needles,
        // leaves, grass); a double-sided wall or cloth does not glow through.
        if (foliage) {
            float back = max(-rawNDotL, 0.0);
            float forward = pow(clamp(dot(V, -L), 0.0, 1.0), 8.0);
            float transmission = back * 0.3 + forward * 0.5 + 0.08;
            vec3 radianceThrough = light.colorIntensity.rgb * light.colorIntensity.a * attenuation;
            // Light through a leaf is filtered by it twice over: deeper and
            // more saturated than its surface colour.
            directLighting += baseColor.rgb * baseColor.rgb * radianceThrough * transmission * visibility / kPi;
        }
        if (skin) {
            vec3 radiance = light.colorIntensity.rgb * light.colorIntensity.a * attenuation;
            vec3 nDotLc = vec3(dot(skinNr, L), dot(skinNg, L), dot(skinNb, L));
            vec3 wrapped = clamp((nDotLc + kSkinWrap) / (1.0 + kSkinWrap), 0.0, 1.0);
            vec3 shadowC = pow(vec3(max(visibility, 0.0)), vec3(0.55, 0.85, 1.0));
            vec3 lit = baseColor.rgb / kPi * wrapped * shadowC;
            // Through thin parts: strongest looking into the light.
            float through = translucency * (pow(clamp(dot(V, -L), 0.0, 1.0), 4.0) * 0.7 +
                                            max(-dot(smoothN, L), 0.0) * 0.3);
            lit += baseColor.rgb * vec3(1.0, 0.3, 0.16) * through * visibility / kPi;
            if (nDotL > 0.0) {
                // Two lobes: the skin's sheen plus a tighter one from its oil.
                vec3 H = normalize(V + L);
                float nDotH = max(dot(N, H), 0.0);
                vec3 F = fresnelSchlick(max(dot(H, V), 0.0), f0);
                float D = mix(distributionGgx(nDotH, roughness),
                              distributionGgx(nDotH, max(roughness * 0.55, 0.08)), 0.2);
                float G = geometrySchlickGgx(nDotV, roughness) * geometrySchlickGgx(nDotL, roughness);
                lit += D * G * F / max(4.0 * nDotV, 1.0e-5) * visibility * mix(1.0, occlusion, 0.7);
            }
            directLighting += lit * radiance;
            continue;
        }
        if (nDotL <= 0.0)
            continue;
        vec3 H = normalize(V + L);
        float nDotH = max(dot(N, H), 0.0);
        float hDotV = max(dot(H, V), 0.0);
        vec3 F = fresnelSchlick(hDotV, f0);
        float D = distributionGgx(nDotH, roughness);
        float G = geometrySchlickGgx(nDotV, roughness) * geometrySchlickGgx(nDotL, roughness);
        vec3 specular = D * G * F / max(4.0 * nDotV * nDotL, 1.0e-5);
        vec3 diffuseWeight = (vec3(1.0) - F) * (1.0 - metallic);
        vec3 diffuse = diffuseWeight * baseColor.rgb / kPi;

        vec3 radiance = light.colorIntensity.rgb * light.colorIntensity.a * attenuation;
        directLighting += (diffuse + specular) * radiance * nDotL * visibility;
    }

    vec3 ambient = ubo.ambientColor.rgb * baseColor.rgb * (1.0 - metallic) * occlusion;
    // The share of the sky's specular light this pixel already reflects;
    // the screen-space reflections replace exactly this much of it.
    float reflectionShare = 0.0;
    if (ubo.atmosphere.w > 0.0) {
        // Image lighting from the sky: a coarse mip approximates the
        // irradiance around N; reflections blur with roughness. A reflection
        // that points into the surface is hidden by it.
        float maxMip = float(textureQueryLevels(skyMap) - 1);
        vec3 irradiance = textureLod(skyMap, skyMapUv(skin ? skinNg : N), max(maxMip - 1.0, 0.0)).rgb * kPi;
        vec3 R = reflect(-V, N);
        vec3 prefiltered = textureLod(skyMap, skyMapUv(R), roughness * max(maxMip - 1.0, 0.0)).rgb;
        vec2 brdf = environmentBrdf(roughness, nDotV);
        float horizon = clamp(1.0 + dot(R, N), 0.0, 1.0);
        vec3 diffuseSky = irradiance * baseColor.rgb * (1.0 - metallic) / kPi;
        vec3 specularSky = prefiltered * (f0 * brdf.x + brdf.y) * horizon * horizon;
        ambient += ubo.atmosphere.w * occlusion * (diffuseSky + specularSky);
        // One scalar channel holds the share, so the per-channel F term is
        // taken at its luminance (nearly constant for dielectrics).
        float reflectance = dot(f0 * brdf.x + brdf.y, vec3(0.2126, 0.7152, 0.0722));
        reflectionShare = occlusion * max(reflectance, 0.0) * horizon * horizon;
    }
    vec3 color = ambient + directLighting + emissive;
    // Linear HDR radiance; exposure and tonemapping happen in the post pass.
    fragColor = vec4(max(color, vec3(0.0)), baseColor.a);
    ambientColor = vec4(max(ambient, vec3(0.0)), 1.0);
    // The surface as screen-space reflections see it: rg the world normal
    // (octahedral), b roughness, a the share of sky light it reflects.
    surfaceOut = vec4(octEncode(N), roughness, reflectionShare);
}
