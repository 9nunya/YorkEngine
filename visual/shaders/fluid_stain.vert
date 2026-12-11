#version 450

// A liquid stain (fluid renderer's surface layer) as the box it can reach on
// its surface: the mark, its satellites and its runs, and a few centimetres
// either side of the surface. Only the faces turned away from the camera are
// kept, so each pixel the box covers is shaded once, from outside the box or
// inside it, whatever the winding.
layout(location = 0) in vec4 inPositionRadius;
layout(location = 1) in vec4 inNormalThickness;
layout(location = 2) in vec4 inAlongElongation;
layout(location = 3) in vec4 inParams;

#include "frame_uniforms.glsl"

layout(location = 0) flat out vec4 vPositionRadius;
layout(location = 1) flat out vec4 vNormalThickness;
layout(location = 2) flat out vec4 vAlongElongation;
layout(location = 3) flat out vec4 vParams;

// The six faces of [-1, 1]^3: outward axis and its two in-face axes.
const vec3 kFaceAxis[6] = vec3[](vec3(1, 0, 0), vec3(-1, 0, 0), vec3(0, 1, 0), vec3(0, -1, 0), vec3(0, 0, 1), vec3(0, 0, -1));
const vec2 kQuad[6] = vec2[](vec2(-1, -1), vec2(1, -1), vec2(1, 1), vec2(-1, -1), vec2(1, 1), vec2(-1, 1));

void main() {
    vPositionRadius = inPositionRadius;
    vNormalThickness = inNormalThickness;
    vAlongElongation = inAlongElongation;
    vParams = inParams;

    vec3 n = normalize(inNormalThickness.xyz);
    vec3 a = normalize(inAlongElongation.xyz - n * dot(inAlongElongation.xyz, n));
    vec3 b = cross(n, a);
    float radius = inPositionRadius.w;
    float elongation = inAlongElongation.w;
    float splash = inParams.w;
    float run = inParams.z;
    // Its reach in the surface: lobes all round, satellites ahead.
    // (FluidRenderer::recordStains sizes its screen rectangle the same way.)
    float side = radius * (2.4 + 1.2 * splash);
    float ahead = radius * elongation * (2.4 + 4.6 * splash);
    float behind = radius * elongation * 2.2;
    vec2 aRange = vec2(-behind, ahead);
    vec2 bRange = vec2(-side, side);
    // And down a wall, as far as it ran.
    vec3 down = vec3(0.0, -1.0, 0.0) + n * n.y;
    if (run > 0.0 && dot(down, down) > 1.0e-6) {
        down = normalize(down);
        float da = dot(down, a) * run;
        float db = dot(down, b) * run;
        aRange += vec2(min(da, 0.0), max(da, 0.0));
        bRange += vec2(min(db, 0.0), max(db, 0.0));
    }
    float slab = 0.03 + radius * 0.15;

    int face = gl_VertexIndex / 6;
    vec3 axis = kFaceAxis[face];
    vec3 u = abs(axis.x) > 0.5 ? vec3(0, 1, 0) : vec3(1, 0, 0);
    vec3 v = cross(axis, u);
    vec2 corner = kQuad[gl_VertexIndex % 6];
    vec3 unit = axis + u * corner.x + v * corner.y; // in [-1, 1]^3: x along, y normal, z across

    vec3 centre = inPositionRadius.xyz + a * (0.5 * (aRange.x + aRange.y)) + b * (0.5 * (bRange.x + bRange.y));
    vec3 halfA = a * (0.5 * (aRange.y - aRange.x));
    vec3 halfB = b * (0.5 * (bRange.y - bRange.x));
    vec3 halfN = n * slab;
    vec3 world = centre + halfA * unit.x + halfN * unit.y + halfB * unit.z;

    // A face turned toward the camera is dropped (collapsed to nothing).
    vec3 faceNormal = normalize(halfA * axis.x + halfN * axis.y + halfB * axis.z);
    vec3 faceCentre = centre + halfA * axis.x + halfN * axis.y + halfB * axis.z;
    if (dot(faceNormal, faceCentre - ubo.cameraPosition.xyz) <= 0.0) {
        gl_Position = vec4(0.0, 0.0, 2.0, 1.0);
        return;
    }
    gl_Position = ubo.projection * ubo.view * vec4(world, 1.0);
}
