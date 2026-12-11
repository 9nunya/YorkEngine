#version 450

layout(location = 0) in vec2 vUv0;
layout(location = 1) in vec2 vUv1;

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
} material;

vec2 transformedUv(vec2 uv) {
    vec2 scaled = uv * material.baseColorTransform.scaleOffset.xy;
    float cosine = material.baseColorTransform.rotation.x;
    float sine = material.baseColorTransform.rotation.y;
    vec2 rotated = vec2(cosine * scaled.x - sine * scaled.y,
                        sine * scaled.x + cosine * scaled.y);
    return rotated + material.baseColorTransform.scaleOffset.zw;
}

void main() {
    if (material.alphaMode != 1u)
        return;
    vec2 uv = material.textureTexCoordSets0.x == 1u ? vUv1 : vUv0;
    vec2 maskUv = transformedUv(uv);
    // As standard.frag: keep cut-out coverage in the smaller mips.
    float alpha = texture(baseColorMap, maskUv).a * material.baseColorFactor.a *
                  (1.0 + max(textureQueryLod(baseColorMap, maskUv).x, 0.0) * 0.25);
    if (alpha < material.alphaCutoff)
        discard;
}
