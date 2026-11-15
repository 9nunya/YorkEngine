#version 450

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec2 inUv0;
layout(location = 2) in vec3 inNormal;
layout(location = 3) in vec4 inTangent;
layout(location = 4) in vec2 inUv1;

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

layout(push_constant) uniform ObjectTransform {
    mat4 model;
    vec4 color;
} objectTransform;

layout(location = 0) out vec2 vUv0;
layout(location = 1) out vec2 vUv1;
layout(location = 2) out vec3 vNormalWorld;
layout(location = 3) out vec4 vTangentWorld;
layout(location = 4) out vec3 vWorldPosition;
layout(location = 5) out vec4 vLightSpacePos;

void main() {
    mat3 model3 = mat3(objectTransform.model);
    vec4 worldPosition = objectTransform.model * vec4(inPosition, 1.0);
    vUv0 = inUv0;
    vUv1 = inUv1;
    vNormalWorld = normalize(transpose(inverse(model3)) * inNormal);

    vec3 tangent = normalize(model3 * inTangent.xyz);
    tangent = normalize(tangent - vNormalWorld * dot(vNormalWorld, tangent));
    float handedness = inTangent.w * (determinant(model3) < 0.0 ? -1.0 : 1.0);
    vTangentWorld = vec4(tangent, handedness);

    vWorldPosition = worldPosition.xyz;
    vLightSpacePos = ubo.lightViewProj * worldPosition;
    gl_Position = ubo.projection * ubo.view * worldPosition;
}
