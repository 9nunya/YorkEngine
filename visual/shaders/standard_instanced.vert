#version 450

// standard.vert for instanced draws: the model matrix comes per instance
// (binding 1); push constants carry the batch's tint and wind parameters.
layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec2 inUv0;
layout(location = 2) in vec3 inNormal;
layout(location = 3) in vec4 inTangent;
layout(location = 4) in vec2 inUv1;
layout(location = 5) in mat4 inModel;
layout(location = 9) in vec4 inColor;

#include "frame_uniforms.glsl"
#define INSTANCE_WIND
layout(location = 10) in vec4 inWind;
#include "wind.glsl"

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

void main() {
    mat3 model3 = mat3(inModel);
    vec4 worldPosition = inModel * vec4(inPosition, 1.0);
    worldPosition.xyz += windOffset(worldPosition.xyz, inModel[3].xyz, objectTransform.params);
    vColor = inColor;
    vRoughnessOverride = -1.0;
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
