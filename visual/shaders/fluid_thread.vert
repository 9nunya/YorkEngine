#version 450

// A length of a liquid thread in the air (FluidDraw::threads): a round body
// from A to B, as thick at each end as its radius there and thinner between
// (the neck a stretching thread draws out). One screen rectangle along it;
// the fragment shader finds the body in it (fluid_thread.frag). A drop on
// its own is a short one with a thin tail. Joined lengths share their ends,
// so a stream is one unbroken body however far apart its points are.
layout(location = 0) in vec4 inA;      // World (m), radius
layout(location = 1) in vec4 inB;
layout(location = 2) in vec4 inParams; // x neck radius (m), y seed

#include "frame_uniforms.glsl"
#include "fluid_constants.glsl"

layout(location = 0) out vec3 vRay;            // view space, z = -1
layout(location = 1) flat out vec4 vA;         // view space, radius
layout(location = 2) flat out vec4 vB;
layout(location = 3) flat out vec2 vNeck;      // neck radius (m), seed

const vec2 kCorners[6] = vec2[](vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(1.0, 1.0),
                                vec2(-1.0, -1.0), vec2(1.0, 1.0), vec2(-1.0, 1.0));

void main() {
    vec3 a = (ubo.view * vec4(inA.xyz, 1.0)).xyz;
    vec3 b = (ubo.view * vec4(inB.xyz, 1.0)).xyz;
    if (-a.z < 0.02 || -b.z < 0.02 || max(inA.w, inB.w) <= 0.0) {
        gl_Position = vec4(0.0, 0.0, -1.0, 1.0);
        return;
    }
    vec4 ca = ubo.projection * vec4(a, 1.0);
    vec4 cb = ubo.projection * vec4(b, 1.0);
    vec2 toPixels = 0.5 / c.screen.xy;
    vec2 pa = ca.xy / ca.w * toPixels;
    vec2 pb = cb.xy / cb.w * toPixels;
    float ra = inA.w * c.screen.z / -a.z + 1.5;
    float rb = inB.w * c.screen.z / -b.z + 1.5;
    vec2 along = pb - pa;
    float apart = length(along);
    along = apart > 1.0e-3 ? along / apart : vec2(1.0, 0.0);
    vec2 side = vec2(-along.y, along.x);
    vec2 corner = kCorners[gl_VertexIndex];
    float r = max(ra, rb) * 1.05;
    vec2 pixel = (corner.x < 0.0 ? pa - along * r : pb + along * r) + side * corner.y * r;
    vec2 ndc = pixel / toPixels;
    vRay = vec3((ndc + ubo.projection[2].xy) / vec2(ubo.projection[0][0], ubo.projection[1][1]), -1.0);
    vA = vec4(a, inA.w);
    vB = vec4(b, inB.w);
    vNeck = inParams.xy;
    gl_Position = vec4(ndc, 0.0, 1.0);
}
