#version 450

// Grass and ground foliage, main pass: clumps rebuilt from the compact
// resident instance (see grass_instance.glsl), feeding grass.frag.
layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec2 inUv0;
layout(location = 2) in vec3 inNormal;

#include "frame_uniforms.glsl"
#include "wind.glsl"
#include "grass_instance.glsl"

// Same 96-byte layout as the instanced programs' push block: the model
// matrix slot is unused by instanced draws, so its first column carries the
// distance LOD (InstanceBatch::grassLod).
layout(push_constant) uniform GrassBatch {
    vec4 lod;
    vec4 unused0;
    vec4 unused1;
    vec4 unused2;
    vec4 color;
    vec4 params;
} batch;

layout(location = 0) out vec2 vUv0;
layout(location = 2) out vec3 vNormalWorld;
layout(location = 4) out vec3 vWorldPosition;
layout(location = 6) out vec4 vColor;

void main() {
    GrassVertex v = grassVertex(inPosition, inNormal, batch.lod, batch.params);
    uint tint = batch.lod.w > 0.5 ? 1u : min(inTint & 0xFFu, 7u);
    vec3 colour = ubo.grassTint[tint].rgb;
    // Stained as far as there is blood on it: a few drops darken it, a pool
    // soaks it through.
    colour = mix(colour, vec3(0.19, 0.015, 0.012), smoothstep(kGrassBloodShow * 0.5, 0.55, v.blood));
    vColor = vec4(colour, 1.0);
    vUv0 = inUv0;
    vNormalWorld = v.normal;
    vWorldPosition = v.world;
    gl_Position = v.culled ? kGrassCulledPosition : ubo.projection * ubo.view * vec4(v.world, 1.0);
}
