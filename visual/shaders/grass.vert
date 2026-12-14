#version 450

// Grass and ground foliage, main pass: clumps rebuilt from the compact
// resident instance (see grass_instance.glsl), feeding grass.frag.
layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec2 inUv0;
layout(location = 2) in vec3 inNormal;

#include "frame_uniforms.glsl"
#include "grass_instance.glsl"

// Liquid lying on the ground (the GPU liquid's surface layer): linear colour
// and amount of a pool or its residue round each point.
layout(set = 0, binding = 3) uniform sampler2D liquidStainMap;

vec4 liquidStain(vec2 xz) {
    if (ubo.weather.w < 0.5)
        return vec4(0.0);
    vec2 uv = (xz - ubo.liquidStainArea.xy) * ubo.liquidStainArea.z;
    if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0))))
        return vec4(0.0);
    return textureLod(liquidStainMap, uv, 0.0);
}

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
// Root (0) to tip (1) along the blade: the tip is thinner and lets more
// light through (grass_shading.glsl, solid blades).
layout(location = 7) out float vTip;

void main() {
    GrassVertex v = grassVertex(inPosition, inNormal, batch.lod, batch.params);
    bool naturalColor = (uint(batch.lod.w) & 1u) != 0u;
    uint tint = min(inTint & 0xFFu, 7u);
    vec3 colour = naturalColor ? vec3(mix(0.62, 1.0, clamp(inPosition.y, 0.0, 1.0))) : ubo.grassTint[tint].rgb;
    // Every blade its own shade: lighter and darker blades, and now and then
    // an older yellowing one, so a clump is not one flat colour.
    float id = inBlade.x;
    colour *= mix(0.8, 1.14, fract(id * 17.13));
    if (!naturalColor)
        colour = mix(colour, colour * vec3(1.2, 1.08, 0.55), smoothstep(0.84, 0.97, fract(id * 5.37)) * 0.7);
    // Stained as far as there is blood on it: a few drops darken it, a pool
    // soaks it through.
    colour = mix(colour, vec3(0.19, 0.015, 0.012), smoothstep(kGrassBloodShow * 0.5, 0.55, v.blood));
    // And by a pool lying among it, or what it dried to.
    vec4 liquid = liquidStain(v.world.xz);
    colour = mix(colour, liquid.rgb, liquid.a * 0.85);
    vColor = vec4(colour, 1.0);
    vUv0 = inUv0;
    vTip = clamp(inBlade.y, 0.0, 1.0);
    vNormalWorld = v.normal;
    vWorldPosition = v.world;
    gl_Position = v.culled ? kGrassCulledPosition : ubo.projection * ubo.view * vec4(v.world, 1.0);
}
