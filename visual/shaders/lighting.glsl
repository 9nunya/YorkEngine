// Lighting shared by the scene's surfaces (standard.frag) and the liquid
// (fluid_composite.frag, fluid_sprite.frag): the GGX specular terms, Schlick's
// Fresnel, the sun's cascaded shadow and how much of each frame light reaches
// a point. Include after frame_uniforms.glsl and the frame set's
// `shadowMap` (set 0, binding 1); shadowNoise() reads gl_FragCoord, so this
// is for fragment shaders only.

const float kPi = 3.14159265359;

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

// Four points in a unit disc, one from each quadrant, for the shadow filter.
const vec2 kPoisson4[4] = vec2[](
    vec2(-0.840, -0.074), vec2(0.185, -0.893), vec2(0.962, -0.195), vec2(-0.203, 0.621));

float shadowNoise() {
    return fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
}

// Visibility of `worldPosition` from cascade `c`, or -1 when the point is
// outside it.
float cascadeShadow(int c, vec3 worldPosition, float normalDotLight, vec3 normal, float rotation, out float edge) {
    edge = 0.0;
    float texelWorld = ubo.cascadeParams[c].x;
    // Normal offset: pushed off the surface by about a texel and a half so
    // it never compares against its own rasterized depth.
    vec3 offset = normal * texelWorld * 1.5 * (1.0 - 0.5 * normalDotLight);
    mat4 lightProj = ubo.cascadeViewProj[c];
    vec4 lightSpace = lightProj * vec4(worldPosition + offset, 1.0);
    vec3 ndc = lightSpace.xyz / lightSpace.w;
    if (ndc.z < 0.0 || ndc.z > 1.0 || any(greaterThan(abs(ndc.xy), vec2(0.97))))
        return -1.0;
    edge = max(abs(ndc.x), abs(ndc.y));
    vec2 uv = vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    float referenceDepth = ndc.z - 0.00005;
    // A penumbra about 6 cm wide however fine the cascade, but never
    // under a texel and a half.
    vec2 atlasSize = vec2(textureSize(shadowMap, 0));
    vec2 atlasTexel = 1.0 / atlasSize;
    // An orthographic cascade has three perpendicular (scaled) axes. Solve
    // n dot dx = 0 for depth at each tap on the receiver plane, not only the
    // centre fragment. A constant centre depth incorrectly self-shadows the
    // uphill side of every filter footprint at low solar elevations.
    vec3 lx = vec3(lightProj[0].x, lightProj[1].x, lightProj[2].x);
    vec3 ly = vec3(lightProj[0].y, lightProj[1].y, lightProj[2].y);
    vec3 lz = vec3(lightProj[0].z, lightProj[1].z, lightProj[2].z);
    vec3 axisScale2 = vec3(dot(lx, lx), dot(ly, ly), dot(lz, lz));
    float normalZ = dot(normal, lz);
    float depthDenom = max(abs(normalZ), 0.015 * sqrt(axisScale2.z));
    depthDenom *= normalZ < 0.0 ? -1.0 : 1.0;
    vec2 depthPerTexel = -vec2(dot(normal, lx), -dot(normal, ly))
        * (axisScale2.z / depthDenom) / axisScale2.xy * (4.0 * atlasTexel);
    vec2 centre = shadowAtlasUv(c, uv) * atlasSize - 0.5;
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
        vec2 texel = atlas * atlasSize - 0.5;
        float depth00 = referenceDepth + dot(floor(texel) - centre, depthPerTexel);
        // textureGather returns bottom-left, bottom-right, top-right, top-left
        // in texture coordinates (Y increases downward on this atlas).
        vec4 ref = depth00 + vec4(depthPerTexel.y, depthPerTexel.x + depthPerTexel.y, depthPerTexel.x, 0.0);
        vec4 lit = step(ref, depths);
        vec2 f = fract(texel);
        sum += mix(mix(lit.w, lit.z, f.x), mix(lit.x, lit.y, f.x), f.y);
    }
    return sum / 4.0;
}

// The sun's visibility at `worldPosition` (1 without a shadow light).
float sampleShadow(vec3 worldPosition, float normalDotLight, vec3 normal) {
    if (ubo.counts.y == 0u)
        return 1.0;
    float rotation = shadowNoise() * 6.2831853;
    // The sharpest cascade that holds the point; near its edge, fade into
    // the next one so the change of resolution does not show as a line.
    for (int c = 0; c < 4; ++c) {
        float edge;
        float visibility = cascadeShadow(c, worldPosition, normalDotLight, normal, rotation, edge);
        if (visibility < 0.0)
            continue;
        float blend = smoothstep(0.8, 0.95, edge);
        if (blend > 0.0 && c < 3) {
            float nextEdge;
            float next = cascadeShadow(c + 1, worldPosition, normalDotLight, normal, rotation, nextEdge);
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

// The direction toward frame light `light` from `worldPosition` (`L`) and the
// share of its intensity that arrives there (distance, range and cone), or
// false when the point sits on a point or spot light.
bool lightIncidence(LightData light, vec3 worldPosition, out vec3 L, out float attenuation) {
    uint lightType = uint(max(light.positionType.w, 0.0) + 0.5);
    attenuation = 1.0;
    if (lightType == 0u) {
        L = normalize(light.directionRange.xyz);
        return true;
    }
    vec3 toLight = light.positionType.xyz - worldPosition;
    float distance2 = dot(toLight, toLight);
    float range = light.directionRange.w;
    if (distance2 <= 1.0e-10 || (range > 0.0 && distance2 >= range * range)) {
        L = vec3(0.0, 1.0, 0.0);
        return false;
    }
    float invDistance = inversesqrt(distance2);
    L = toLight * invDistance;
    attenuation = 1.0 / max(distance2, 0.01);
    if (range > 0.0) {
        float rangeFade = clamp(1.0 - distance2 * invDistance / range, 0.0, 1.0);
        attenuation *= rangeFade * rangeFade;
    }
    if (lightType == 2u) {
        float coneCos = dot(normalize(worldPosition - light.positionType.xyz),
                            normalize(light.directionRange.xyz));
        attenuation *= smoothstep(light.spotAndShadow.y, light.spotAndShadow.x, coneCos);
    }
    return true;
}

// Whether frame light `index` is the one the shadow cascades are drawn for.
bool isShadowLight(uint index) {
    return ubo.counts.y != 0u && index == ubo.counts.y - 1u;
}
