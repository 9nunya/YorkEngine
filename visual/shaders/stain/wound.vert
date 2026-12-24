#version 450

// A MeshPart's resting shape rasterized in its uv0 space (WoundAtlases), like
// uv.vert, moved a texel or so by `offset`: drawn first shifted each way and
// last in place, the charts' own colours fill the gutter round them.
layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec2 inUv0;
layout(location = 2) in vec3 inNormal;

layout(push_constant) uniform Push {
    vec4 scale;  // xyz metres per model unit
    vec2 offset; // NDC
    uint first;
    uint count;
} push;

layout(location = 0) out vec3 vPosition;
layout(location = 1) out vec3 vNormal;

void main() {
    vPosition = inPosition * push.scale.xyz;
    vNormal = inNormal / max(push.scale.xyz, vec3(1.0e-6));
    gl_Position = vec4(inUv0 * 2.0 - 1.0 + push.offset, 0.0, 1.0);
}
