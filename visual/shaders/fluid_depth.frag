#version 450

// The nearest liquid surface per pixel: each drop writes its front's real
// depth, so the depth test keeps the nearest, and its forward distance (m)
// into the colour target (no blending needed). Drops behind the scene are
// dropped against the opaque depth.
layout(location = 0) in vec2 vCorner;
layout(location = 1) in vec3 vCenter;
layout(location = 2) in float vRadius;
layout(location = 3) in vec2 vAxis;
layout(location = 4) in float vAlong;

layout(set = 0, binding = 0) uniform sampler2D sceneDepth;

#include "fluid_splat.glsl"

layout(location = 0) out float outDistance;

void main() {
    vec3 surface;
    float half_;
    if (!splatSurface(vCorner, vCenter, vRadius, vAxis, vAlong, surface, half_))
        discard;
    vec4 clip = splat.projection * vec4(surface, 1.0);
    float depth = clip.z / clip.w;
    if (depth >= texelFetch(sceneDepth, ivec2(gl_FragCoord.xy), 0).r)
        discard;
    gl_FragDepth = depth;
    outDistance = -surface.z;
}
