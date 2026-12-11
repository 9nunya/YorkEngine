#version 450

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec2 inUv0;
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

layout(push_constant) uniform ShadowTransform {
    mat4 model;
} objectTransform;

layout(location = 0) out vec2 vUv0;
layout(location = 1) out vec2 vUv1;

void main() {
    vUv0 = inUv0;
    vUv1 = inUv1;
    // `model` arrives already multiplied by the cascade's projection.
    gl_Position = objectTransform.model * vec4(inPosition, 1.0);
}
