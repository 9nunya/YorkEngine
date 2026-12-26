#version 450

// A particle (ParticleSprite): a square facing the camera, turned, and drawn
// out along the way it stretches as that looks from here.
layout(location = 0) in vec4 inPosition;
layout(location = 1) in vec4 inStretch;
layout(location = 2) in vec4 inColor;
layout(location = 3) in vec4 inLook;
layout(location = 4) in vec4 inLight;

#include "frame_uniforms.glsl"

layout(location = 0) out vec2 vUv;           // -1..1
layout(location = 1) out vec3 vWorld;
layout(location = 2) flat out vec4 vColor;
layout(location = 3) flat out vec4 vLook;
layout(location = 4) flat out vec4 vLight;
layout(location = 5) flat out float vAspect; // length over width

const vec2 kCorners[6] = vec2[](vec2(-1, -1), vec2(1, -1), vec2(1, 1), vec2(-1, -1), vec2(1, 1), vec2(-1, 1));

void main() {
    vec2 corner = kCorners[gl_VertexIndex];
    vec3 centre = (ubo.view * vec4(inPosition.xyz, 1.0)).xyz;
    vec3 drawnOut = mat3(ubo.view) * inStretch.xyz;
    float length_ = length(drawnOut.xy);
    float r = inPosition.w;
    vec2 u, v;
    if (length_ > 1.0e-5) {
        v = drawnOut.xy / length_;
        u = vec2(v.y, -v.x);
    } else {
        v = vec2(-sin(inStretch.w), cos(inStretch.w));
        u = vec2(v.y, -v.x);
    }
    vec3 at = centre + vec3(u * corner.x * r + v * corner.y * (r + length_), 0.0);
    vAspect = (r + length_) / max(r, 1.0e-6);
    vUv = corner;
    vWorld = ubo.cameraPosition.xyz + transpose(mat3(ubo.view)) * at;
    vColor = inColor;
    vLook = inLook;
    vLight = inLight;
    gl_Position = ubo.projection * vec4(at, 1.0);
}
