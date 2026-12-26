#version 450

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec2 inUv0;
layout(location = 2) in vec3 inNormal;
layout(location = 3) in vec4 inTangent;
layout(location = 4) in vec2 inUv1;
layout(location = 9) in vec4 inColor;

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
    vec4 params;
} objectTransform;

layout(location = 0) out vec2 vUv0;
layout(location = 1) out vec2 vUv1;
layout(location = 2) out vec3 vNormalWorld;
layout(location = 3) out vec4 vTangentWorld;
layout(location = 4) out vec3 vWorldPosition;
layout(location = 6) out vec4 vColor;
layout(location = 7) flat out float vRoughnessOverride;
// Metres along the face's tangent and bitangent, in the part's own frame:
// maps that repeat by the metre stay put on a moving part and never stretch.
layout(location = 8) out vec2 vMetricUv;

// Drawn twice, for the depth alone and then for the picture, and both must
// land on the very same depth (RenderPipeline::getDepthFirstPipeline).
invariant gl_Position;

void main() {
    mat3 model3 = mat3(objectTransform.model);
    vec4 worldPosition = objectTransform.model * vec4(inPosition, 1.0);
    vColor = inColor;
    vRoughnessOverride = objectTransform.params.x;
    vUv0 = inUv0;
    vUv1 = inUv1;
    // The cofactors: the inverse transpose, up to a scale that normalizing
    // takes out again and the sign put back here.
    mat3 cofactors = mat3(cross(model3[1], model3[2]), cross(model3[2], model3[0]), cross(model3[0], model3[1]));
    float mirrored = dot(model3[0], cofactors[0]) < 0.0 ? -1.0 : 1.0;
    vNormalWorld = normalize(cofactors * inNormal) * mirrored;

    vec3 tangent = normalize(model3 * inTangent.xyz);
    tangent = normalize(tangent - vNormalWorld * dot(vNormalWorld, tangent));
    float handedness = inTangent.w * mirrored;
    vTangentWorld = vec4(tangent, handedness);
    vec3 attached = model3 * inPosition;
    vec3 bitangent = normalize(cross(vNormalWorld, tangent)) * handedness;
    vMetricUv = vec2(dot(attached, tangent), dot(attached, bitangent));

    vWorldPosition = worldPosition.xyz;
    gl_Position = ubo.projection * ubo.view * worldPosition;
}
