#version 450

// A corner of a ribbon (ParticleRibbonVertex), already where it belongs.
layout(location = 0) in vec4 inPosition;
layout(location = 1) in vec4 inColor;
layout(location = 2) in vec4 inLook;
layout(location = 3) in vec4 inLight;

#include "frame_uniforms.glsl"

layout(location = 0) out vec4 vWorld;
layout(location = 1) out vec4 vColor;
layout(location = 2) out vec4 vLook;
layout(location = 3) out vec4 vLight;

void main() {
    vWorld = inPosition;
    vColor = inColor;
    vLook = inLook;
    vLight = inLight;
    gl_Position = ubo.projection * ubo.view * vec4(inPosition.xyz, 1.0);
}
