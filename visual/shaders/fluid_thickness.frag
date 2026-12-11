#version 450

// How much liquid each pixel looks through: every drop in front of the scene
// adds the length of its chord there (additive blending), metres.
layout(location = 0) in vec2 vCorner;
layout(location = 1) in vec3 vCenter;
layout(location = 2) in float vRadius;
layout(location = 3) in vec2 vAxis;
layout(location = 4) in float vAlong;

layout(set = 0, binding = 0) uniform sampler2D sceneDepth;

#include "fluid_splat.glsl"

layout(location = 0) out float outThickness;

void main() {
    vec3 surface;
    float half_;
    if (!splatSurface(vCorner, vCenter, vRadius, vAxis, vAlong, surface, half_))
        discard;
    vec4 clip = splat.projection * vec4(surface, 1.0);
    if (clip.z / clip.w >= texelFetch(sceneDepth, ivec2(gl_FragCoord.xy), 0).r)
        discard;
    outThickness = 2.0 * half_ * splat.params.y;
}
