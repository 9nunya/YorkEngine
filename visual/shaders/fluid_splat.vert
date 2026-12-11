#version 450

// Liquid particles as camera-facing impostors (see fluid_splat.glsl).
layout(location = 0) in vec4 inPositionRadius; // per instance: world position, drawn radius
layout(location = 1) in vec4 inVelocity;       // per instance: world velocity

#include "fluid_splat.glsl"

layout(location = 0) out vec2 vCorner;
layout(location = 1) out vec3 vCenter;
layout(location = 2) out float vRadius;
layout(location = 3) out vec2 vAxis;
layout(location = 4) out float vAlong;

const vec2 kCorners[6] = vec2[](vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(1.0, 1.0),
                                vec2(-1.0, -1.0), vec2(1.0, 1.0), vec2(-1.0, 1.0));

void main() {
    vec2 corner = kCorners[gl_VertexIndex];
    float radius = inPositionRadius.w;
    vec3 center = (splat.view * vec4(inPositionRadius.xyz, 1.0)).xyz;
    // A moving drop streaks along its motion across the screen, up to the
    // liquid's limit in radii (a fast spurt reads as a jet, not a row of
    // balls; rain as long thin streaks).
    vec2 motion = (mat3(splat.view) * inVelocity.xyz).xy;
    float speed = length(motion);
    vec2 axis = speed > 1.0e-4 ? motion / speed : vec2(1.0, 0.0);
    float along = min(radius + 0.5 * speed * splat.params.x, max(splat.params.z, 1.0) * radius);
    vec2 side = vec2(-axis.y, axis.x);
    vec3 position = center + vec3(axis * (corner.x * along) + side * (corner.y * radius), 0.0);
    vCorner = corner;
    vCenter = center;
    vRadius = radius;
    vAxis = axis;
    vAlong = along;
    gl_Position = splat.projection * vec4(position, 1.0);
}
