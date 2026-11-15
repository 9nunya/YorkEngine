#version 450

layout(location = 0) in vec2 vUv0;
layout(location = 1) in vec2 vUv1;
layout(location = 2) in vec3 vNormalWorld;
layout(location = 3) in vec4 vTangentWorld;
layout(location = 4) in vec3 vWorldPosition;
layout(location = 5) in vec4 vLightSpacePos;

struct LightData {
    vec4 positionType;
    vec4 directionRange;
    vec4 colorIntensity;
    vec4 spotAndShadow;
};

layout(set = 0, binding = 0) uniform FrameUniforms {
    mat4 view;
    mat4 projection;
    mat4 lightViewProj;
    vec4 cameraPosition;
    vec4 ambientColor;
    uvec4 counts;
    LightData lights[16];
} ubo;

layout(set = 0, binding = 1) uniform sampler2D shadowMap;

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

const float kPi = 3.14159265359;

vec2 selectedUv(uint setIndex) {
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

vec3 toneMapAces(vec3 color) {
    const float a = 2.51;
    const float b = 0.03;
    const float c = 2.43;
    const float d = 0.59;
    const float e = 0.14;
    return clamp((color * (a * color + b)) / (color * (c * color + d) + e),
                 0.0, 1.0);
}

vec3 encodeForTarget(vec3 linearColor) {
    if (ubo.counts.z != 0u)
        return linearColor; // the sRGB attachment performs this conversion
    vec3 color = max(linearColor, vec3(0.0));
    bvec3 low = lessThanEqual(color, vec3(0.0031308));
    vec3 lowValues = color * 12.92;
    vec3 highValues = 1.055 * pow(color, vec3(1.0 / 2.4)) - 0.055;
    return mix(highValues, lowValues, low);
}

float sampleShadow(float normalDotLight) {
    if (ubo.counts.y == 0u || vLightSpacePos.w <= 0.0)
        return 1.0;
    vec3 ndc = vLightSpacePos.xyz / vLightSpacePos.w;
    if (ndc.z < 0.0 || ndc.z > 1.0 || any(greaterThan(abs(ndc.xy), vec2(1.0))))
        return 1.0;

    // The shadow pass uses a negative-height Vulkan viewport, so its rasterized
    // Y coordinate is the inverse of the regular NDC-to-texture mapping.
    vec2 uv = vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    float bias = max(0.0015 * (1.0 - normalDotLight), 0.00025);
    float referenceDepth = ndc.z - bias;
    vec2 texel = 1.0 / vec2(textureSize(shadowMap, 0));
    float sum = 0.0;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            float storedDepth = texture(shadowMap, uv + vec2(x, y) * texel).r;
            sum += referenceDepth <= storedDepth ? 1.0 : 0.0;
        }
    }
    return sum / 9.0;
}

void main() {
    vec4 baseColor = texture(baseColorMap, transformedUv(
        selectedUv(material.textureTexCoordSets0.x), material.baseColorTransform)) * material.baseColorFactor * objectTransform.color;
    if (material.alphaMode == 1u && baseColor.a < material.alphaCutoff)
        discard;

    vec3 N = normalize(vNormalWorld);
    if (!gl_FrontFacing && material.doubleSided != 0u)
        N = -N;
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
    vec3 tangentNormal = texture(normalMap, transformedUv(
        selectedUv(material.textureTexCoordSets0.z), material.normalTransform)).xyz * 2.0 - 1.0;
    tangentNormal.xy *= material.normalScale;
    N = normalize(mat3(T, B, N) * tangentNormal);

    vec4 metallicRoughness = texture(metallicRoughnessMap, transformedUv(
        selectedUv(material.textureTexCoordSets0.y), material.metallicRoughnessTransform));
    float metallic = clamp(material.metallicFactor * metallicRoughness.b, 0.0, 1.0);
    float roughness = clamp(material.roughnessFactor * metallicRoughness.g, 0.04, 1.0);
    float sampledOcclusion = texture(occlusionMap, transformedUv(
        selectedUv(material.textureTexCoordSets0.w), material.occlusionTransform)).r;
    float occlusion = mix(1.0, sampledOcclusion, clamp(material.occlusionStrength, 0.0, 1.0));
    vec3 emissive = texture(emissiveMap, transformedUv(
        selectedUv(material.textureTexCoordSets1.x), material.emissiveTransform)).rgb * material.emissiveFactor.rgb;

    if (material.unlit != 0u) {
        fragColor = vec4(encodeForTarget(toneMapAces(baseColor.rgb + emissive)), baseColor.a);
        return;
    }

    vec3 V = normalize(ubo.cameraPosition.xyz - vWorldPosition);
    float nDotV = max(dot(N, V), 0.0);
    vec3 f0 = mix(vec3(0.04), baseColor.rgb, metallic);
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

        float nDotL = max(dot(N, L), 0.0);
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

        float visibility = 1.0;
        if (ubo.counts.y != 0u && index == ubo.counts.y - 1u)
            visibility = sampleShadow(nDotL);
        vec3 radiance = light.colorIntensity.rgb * light.colorIntensity.a * attenuation;
        directLighting += (diffuse + specular) * radiance * nDotL * visibility;
    }

    vec3 ambient = ubo.ambientColor.rgb * baseColor.rgb * (1.0 - metallic) * occlusion;
    vec3 color = ambient + directLighting + emissive;
    fragColor = vec4(encodeForTarget(toneMapAces(max(color, vec3(0.0)))), baseColor.a);
}
