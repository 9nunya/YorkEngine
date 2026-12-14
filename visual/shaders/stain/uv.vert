#version 450

// A MeshPart rasterized in its own uv0 space (StainAtlases): every triangle
// lands on the atlas texels it samples. The position (model space scaled to
// metres along each axis) and the normal in that space go to the fragment.
layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec2 inUv0;
layout(location = 2) in vec3 inNormal;

layout(push_constant) uniform Splat {
    vec4 scale;  // xyz metres per model unit
    uvec4 range; // x first impact, y impact count
} splat;

layout(location = 0) out vec3 vPosition;
layout(location = 1) out vec3 vNormal;

void main() {
    vPosition = inPosition * splat.scale.xyz;
    vNormal = inNormal / max(splat.scale.xyz, vec3(1.0e-6));
    // uv (0,0) is texel row 0: a positive-height viewport maps NDC y = -1 there.
    gl_Position = vec4(inUv0 * 2.0 - 1.0, 0.0, 1.0);
}
