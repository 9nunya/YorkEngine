#version 450

// A GPU liquid's spray droplets (fluid renderer, after its surface): one quad
// per droplet from the solver's spray render buffer (MpmSolver::
// sprayParticles(), FluidParticle pairs: centre and radius, velocity),
// drawn by the indirect command MpmSolver::kSprayDraws + run. Each is the
// analytic sphere it is, swept along its motion over the shutter
// (c.motion.x seconds, at most c.motion.y radii long) into a prolate
// ellipsoid of the same volume, so a fast droplet reads as a streak and a
// slow one as a bead. A removed droplet (radius 0) is culled.
#include "frame_uniforms.glsl"
#include "fluid_constants.glsl"

layout(std430, set = 1, binding = 0) readonly buffer Spray {
    vec4 spray[]; // centre (m) and radius (m), then velocity (m/s)
};

#include "fluid_ellipsoid_quad.glsl"

void main() {
    vec4 centreRadius = spray[2 * gl_InstanceIndex];
    vec3 velocity = spray[2 * gl_InstanceIndex + 1].xyz;
    float radius = centreRadius.w;
    vec3 center = (ubo.view * vec4(centreRadius.xyz, 1.0)).xyz;
    float forward = -center.z;
    if (forward <= 1.0e-3 || !(radius > 0.0)) {
        gl_Position = vec4(0.0, 0.0, -1.0, 1.0);
        return;
    }
    mat3 toView = mat3(ubo.view);
    float speed = length(velocity);
    vec3 along = speed > 1.0e-4 ? toView * (velocity / speed) : vec3(0.0, 0.0, 1.0);
    // Half the distance swept in the shutter on top of the radius, but the
    // volume of the sphere (a streak thins as it lengthens).
    float stretched = min(radius + 0.5 * speed * c.motion.x, radius * max(c.motion.y, 1.0));
    float across = radius * sqrt(radius / stretched);
    vec3 helper = abs(along.y) < 0.9 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
    vec3 u = normalize(cross(helper, along));
    vec3 axis[3] = vec3[](along, u, cross(along, u));
    emitEllipsoidQuad(centreRadius.xyz, center, forward, axis, vec3(stretched, across, across));
}
