#version 450

// A sheet of liquid (FluidDraw::sheets): a curtain falling off an edge, or a
// film sliding over a curved surface, as triangles with the depth of liquid
// at every corner.
layout(location = 0) in vec4 inPosition; // World (m), depth of liquid (m)
layout(location = 1) in vec4 inNormal;   // xyz, w how whole it is here: 0 torn .. 1

#include "frame_uniforms.glsl"

layout(location = 0) out vec3 vWorld;
layout(location = 1) out vec4 vNormal;
layout(location = 2) out float vDepth;

void main() {
    vWorld = inPosition.xyz;
    vNormal = inNormal;
    vDepth = inPosition.w;
    gl_Position = ubo.projection * ubo.view * vec4(inPosition.xyz, 1.0);
}
