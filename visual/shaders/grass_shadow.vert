#version 450

// Grass into a shadow cascade: the same clump rebuild and thinning as
// grass.vert, projected by the cascade (feeds shadow.frag for the cut-out).
layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec2 inUv0;
layout(location = 2) in vec3 inNormal;

#include "frame_uniforms.glsl"
#include "wind.glsl"
#include "grass_instance.glsl"

layout(push_constant) uniform GrassShadowBatch {
    mat4 viewProjection; // the cascade's
    vec4 params;
    vec4 lod;
} batch;

layout(location = 0) out vec2 vUv0;
layout(location = 1) out vec2 vUv1;

void main() {
    GrassVertex v = grassVertex(inPosition, inNormal, batch.lod, batch.params);
    vUv0 = inUv0;
    vUv1 = inUv0;
    gl_Position = v.culled ? kGrassCulledPosition : batch.viewProjection * vec4(v.world, 1.0);
}
