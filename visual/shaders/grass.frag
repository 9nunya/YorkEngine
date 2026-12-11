#version 450

// A trimmed sibling of standard.frag for grass and ground foliage: the same
// instanced vertex output, but only the work a blade actually needs. Grass
// carries no metallic/roughness, normal, occlusion or emissive maps and is
// lit "like the ground" off its vertex normal, so all of that sampling and
// the tangent-space normal mapping are dropped. Its alpha-masked blades
// defeat the tile GPU's hidden-surface removal, so every stacked blade shades
// under heavy overdraw -- which is why the per-fragment cost is what matters.
// The hero shader's 64-tap soft shadow becomes one bilinear gather in the
// cascade that holds the point: enough for the soft tree-shadows that fall
// across a moving field, a fraction of the cost.

layout(location = 0) in vec2 vUv0;
layout(location = 2) in vec3 vNormalWorld;
layout(location = 4) in vec3 vWorldPosition;
layout(location = 6) in vec4 vColor;

#include "frame_uniforms.glsl"
#include "sky_map.glsl"

layout(set = 0, binding = 1) uniform sampler2D shadowMap;
layout(set = 0, binding = 2) uniform sampler2D skyMap;
layout(set = 1, binding = 0) uniform sampler2D baseColorMap;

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
// The image-lit (ambient) part, for the ambient-occlusion pass to take away.
layout(location = 1) out vec4 ambientColor;
// Grass has no specular reflection, but the opaque pass has a third target
// and every shader that draws into it writes all three.
layout(location = 2) out vec4 surfaceOut;

const float kPi = 3.14159265359;

vec2 octEncode(vec3 n) {
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    vec2 e = n.z >= 0.0 ? n.xy : (1.0 - abs(n.yx)) *
             vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    return e;
}

vec2 transformedUv(vec2 uv, UvTransform t) {
    vec2 scaled = uv * t.scaleOffset.xy;
    vec2 rotated = vec2(t.rotation.x * scaled.x - t.rotation.y * scaled.y,
                        t.rotation.y * scaled.x + t.rotation.x * scaled.y);
    return rotated + t.scaleOffset.zw;
}

// Visibility from the sharpest cascade that holds the point: a single
// bilinear 2x2 gather (four comparisons) where the hero shader takes 64.
float grassShadow(vec3 normal) {
    if (ubo.counts.y == 0u)
        return 1.0;
    for (int c = 0; c < 4; ++c) {
        float texelWorld = ubo.cascadeParams[c].x;
        vec3 offset = normal * texelWorld * 1.5;
        vec4 lightSpace = ubo.cascadeViewProj[c] * vec4(vWorldPosition + offset, 1.0);
        vec3 ndc = lightSpace.xyz / lightSpace.w;
        if (ndc.z < 0.0 || ndc.z > 1.0 || any(greaterThan(abs(ndc.xy), vec2(0.97))))
            continue;
        vec2 uv = vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
        vec2 atlasSize = vec2(textureSize(shadowMap, 0));
        vec2 atlas = shadowAtlasUv(c, uv);
        vec4 depths = textureGather(shadowMap, atlas, 0);
        vec4 lit = step(vec4(ndc.z - 0.00005), depths);
        vec2 f = fract(atlas * atlasSize - 0.5);
        return mix(mix(lit.w, lit.z, f.x), mix(lit.x, lit.y, f.x), f.y);
    }
    return 1.0;
}

void main() {
    vec2 baseColorUv = transformedUv(vUv0, material.baseColorTransform);
    vec4 baseColor = texture(baseColorMap, baseColorUv) * material.baseColorFactor * objectTransform.color * vColor;
    // The same mip-aware cut-out as the hero shader, so thin blades keep their
    // coverage into the distance instead of averaging away.
    if (baseColor.a * (1.0 + max(textureQueryLod(baseColorMap, baseColorUv).x, 0.0) * 0.25) < material.alphaCutoff)
        discard;

    // Grass is lit off its vertex normal (no normal map); blades are
    // double-sided, so the lit face is whichever one faces the camera.
    vec3 N = normalize(vNormalWorld);
    if (!gl_FrontFacing)
        N = -N;
    vec3 albedo = baseColor.rgb;
    vec3 V = normalize(ubo.cameraPosition.xyz - vWorldPosition);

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
        }
        float rawNDotL = dot(N, L);
        bool shadowLight = ubo.counts.y != 0u && index == ubo.counts.y - 1u;
        float visibility = shadowLight ? grassShadow(rawNDotL < 0.0 ? -N : N) : 1.0;
        vec3 radiance = light.colorIntensity.rgb * light.colorIntensity.a * attenuation;
        // Light through the blade (same transmission model as the hero
        // shader's foliage branch), deeper and more saturated than the face.
        float back = max(-rawNDotL, 0.0);
        float forward = pow(clamp(dot(V, -L), 0.0, 1.0), 8.0);
        float transmission = back * 0.3 + forward * 0.5 + 0.08;
        directLighting += albedo * albedo * radiance * transmission * visibility / kPi;
        // Lambert diffuse on the lit face (grass is rough; specular is
        // negligible and dropped).
        float nDotL = max(rawNDotL, 0.0);
        if (nDotL > 0.0)
            directLighting += albedo / kPi * radiance * nDotL * visibility;
    }

    // Diffuse sky image lighting (a coarse irradiance mip); grass roughness is
    // high enough that environment specular is not worth a second sample.
    vec3 ambient = ubo.ambientColor.rgb * albedo;
    if (ubo.atmosphere.w > 0.0) {
        float maxMip = float(textureQueryLevels(skyMap) - 1);
        vec3 irradiance = textureLod(skyMap, skyMapUv(N), max(maxMip - 1.0, 0.0)).rgb * kPi;
        ambient += ubo.atmosphere.w * irradiance * albedo / kPi;
    }

    vec3 color = ambient + directLighting;
    fragColor = vec4(max(color, vec3(0.0)), baseColor.a);
    ambientColor = vec4(max(ambient, vec3(0.0)), 1.0);
    // Rough and specular-free: the reflections pass leaves grass alone.
    surfaceOut = vec4(octEncode(N), 1.0, 0.0);
}
