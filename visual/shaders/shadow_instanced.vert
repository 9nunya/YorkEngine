#version 450

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec2 inUv0;
layout(location = 4) in vec2 inUv1;
layout(location = 5) in mat4 inModel;

#include "frame_uniforms.glsl"
#define INSTANCE_WIND
layout(location = 10) in vec4 inWind;
#include "wind.glsl"

layout(push_constant) uniform ShadowTransform {
    mat4 model;
    vec4 params;
} objectTransform;

layout(location = 0) out vec2 vUv0;
layout(location = 1) out vec2 vUv1;

void main() {
    vUv0 = inUv0;
    vUv1 = inUv1;
    vec4 world = inModel * vec4(inPosition, 1.0);
    world.xyz += windOffset(world.xyz, inModel[3].xyz, objectTransform.params);
    // `model` carries the cascade's projection for instanced draws.
    gl_Position = objectTransform.model * world;
}
