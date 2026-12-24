#version 450

// How far the parts that move by themselves went on screen since last frame
// (Renderer::recordVelocity): drawn again over the finished depth, with this
// frame's vertices and last frame's side by side.
layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inPrevious;

#include "frame_uniforms.glsl"

layout(push_constant) uniform Motion {
    mat4 current;  // object -> clip, without the sub-pixel jitter
    mat4 previous; // the same, as of last frame
} motion;

layout(location = 0) out vec4 vCurrent;
layout(location = 1) out vec4 vPrevious;

void main() {
    vCurrent = motion.current * vec4(inPosition, 1.0);
    vPrevious = motion.previous * vec4(inPrevious, 1.0);
    // Rasterised with the jitter, to land on the depth already there.
    gl_Position = vCurrent;
    gl_Position.xy -= ubo.projection[2].xy * vCurrent.w;
}
