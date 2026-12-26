#version 450

// A length of a liquid's trail over a surface (FluidDraw::trails: what runs
// down skin): the box round the line from A to B, one shaded face per pixel
// whether the camera is outside it or in it (the faces turned away).
layout(location = 0) in vec4 inA;      // World (m), half its width
layout(location = 1) in vec4 inB;
layout(location = 2) in vec4 inParams; // x film at A, y at B (m), z dryness, w metres along the trail at A

#include "frame_uniforms.glsl"

layout(location = 0) flat out vec4 vA;
layout(location = 1) flat out vec4 vB;
layout(location = 2) flat out vec4 vParams;

const vec3 kFaceAxis[6] = vec3[](vec3(1, 0, 0), vec3(-1, 0, 0), vec3(0, 1, 0), vec3(0, -1, 0), vec3(0, 0, 1), vec3(0, 0, -1));
const vec2 kQuad[6] = vec2[](vec2(-1, -1), vec2(1, -1), vec2(1, 1), vec2(-1, -1), vec2(1, 1), vec2(-1, 1));

void main() {
    vA = inA;
    vB = inB;
    vParams = inParams;
    vec3 along = inB.xyz - inA.xyz;
    float apart = length(along);
    along = apart > 1.0e-6 ? along / apart : vec3(0.0, 1.0, 0.0);
    vec3 helper = abs(along.y) < 0.9 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
    vec3 u = normalize(cross(helper, along));
    vec3 v = cross(along, u);
    float reach = max(inA.w, inB.w) * 1.6 + 0.001;
    vec3 centre = 0.5 * (inA.xyz + inB.xyz);
    vec3 halfA = along * (0.5 * apart + reach), halfU = u * reach, halfV = v * reach;
    vec3 axis = kFaceAxis[gl_VertexIndex / 6];
    vec3 p = abs(axis.x) > 0.5 ? vec3(0, 1, 0) : vec3(1, 0, 0);
    vec2 corner = kQuad[gl_VertexIndex % 6];
    vec3 unit = axis + p * corner.x + cross(axis, p) * corner.y;
    vec3 facing = halfA * axis.x + halfU * axis.y + halfV * axis.z;
    if (dot(facing, centre + facing - ubo.cameraPosition.xyz) <= 0.0) {
        gl_Position = vec4(0.0, 0.0, 2.0, 1.0);
        return;
    }
    gl_Position = ubo.projection * ubo.view * vec4(centre + halfA * unit.x + halfU * unit.y + halfV * unit.z, 1.0);
}
