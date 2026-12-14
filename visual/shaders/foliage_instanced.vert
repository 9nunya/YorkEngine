#version 450

// Distant foliage only needs the varyings consumed by grass.frag.
layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec2 inUv0;
layout(location = 2) in vec3 inNormal;
layout(location = 5) in mat4 inModel;
layout(location = 9) in vec4 inColor;
layout(location = 10) in vec4 inWind;

#include "frame_uniforms.glsl"
#define INSTANCE_WIND
#include "wind.glsl"

layout(push_constant) uniform ObjectTransform {
    mat4 model;
    vec4 color;
    vec4 params;
} objectTransform;

layout(location = 0) out vec2 vUv0;
layout(location = 2) out vec3 vNormalWorld;
layout(location = 4) out vec3 vWorldPosition;
layout(location = 6) out vec4 vColor;

void main() {
    vec4 world = inModel * vec4(inPosition, 1.0);
    world.xyz += windOffset(world.xyz, inModel[3].xyz, objectTransform.params);

    vec3 x = inModel[0].xyz;
    vec3 y = inModel[1].xyz;
    vec3 z = inModel[2].xyz;
    // Inverse-transpose up to scale. Fragment shading normalizes the
    // interpolant, so only the determinant sign is needed.
    vec3 yz = cross(y, z);
    vec3 normal = mat3(yz, cross(z, x), cross(x, y)) * inNormal;
    vNormalWorld = normalize(normal * (dot(x, yz) < 0.0 ? -1.0 : 1.0));
    vUv0 = inUv0;
    vColor = inColor;
    vWorldPosition = world.xyz;
    gl_Position = ubo.projection * ubo.view * world;
}
