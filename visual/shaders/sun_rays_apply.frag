#version 450

// Adds the blurred shafts over the scene (additive blend).
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

#include "cinematic.glsl"

void main() {
    vec3 rays = textureLod(primary, vUv, 0.0).rgb;
    outColor = vec4(rays * cinematic.extra.x * cinematic.sun.z, 0.0);
}
