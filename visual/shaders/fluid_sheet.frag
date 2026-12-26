#version 450

// A sheet of liquid, lit like the rest of it (fluid_shading.glsl) with the
// little depth it has: thin it is a clear red skin, folded or at its rims
// dark. Where it is torn its edge is drawn by a noise that moves with the
// liquid's place, so a hole is round and ragged, not a missing square.
layout(location = 0) in vec3 vWorld;
layout(location = 1) in vec4 vNormal;
layout(location = 2) in float vDepth;
layout(location = 0) out vec4 outColor;

#include "frame_uniforms.glsl"
#include "sky_map.glsl"

layout(set = 0, binding = 1) uniform sampler2D shadowMap;
layout(set = 0, binding = 2) uniform sampler2D skyMap;

#include "lighting.glsl"
#include "fluid_constants.glsl"
#include "fluid_shading.glsl"
#include "fluid_stain.glsl"

void main() {
    // It tears raggedly, in long fingers down the way it falls.
    float noise = 0.6 * stainNoise(vWorld.xz * 60.0 + vWorld.y * vec2(17.0, 23.0)) + 0.4 * stainNoise(vWorld.xz * 150.0 + vWorld.y * vec2(61.0, 47.0));
    float whole = vNormal.w + (noise - 0.5) * 0.5 * smoothstep(1.0, 0.7, vNormal.w);
    float edge = max(fwidth(whole), 1.0e-4);
    float cover = clamp((whole - 0.5) / edge + 0.5, 0.0, 1.0);
    if (cover <= 0.01)
        discard;
    float forward = -(ubo.view * vec4(vWorld, 1.0)).z;
    vec3 V = normalize(ubo.cameraPosition.xyz - vWorld);
    vec3 N = normalize(vNormal.xyz);
    if (dot(N, V) < 0.0)
        N = -N;
    // Ripples running through it.
    float r = 0.35;
    N = normalize(N + r * (vec3(stainNoise(vWorld.xy * 70.0), stainNoise(vWorld.yz * 70.0 + 5.0), stainNoise(vWorld.zx * 70.0 + 9.0)) - 0.5));
    float slant = clamp(abs(dot(N, V)), 0.25, 1.0);
    // Its rim is round and holds what was drawn back out of the hole. Light
    // crosses blood many times before it leaves: thin is still red.
    float rim = 1.0 + 1.5 * (1.0 - smoothstep(0.5, 0.68, whole));
    outColor = vec4(shadeLiquid(gl_FragCoord.xy * c.screen.xy, vWorld, N, V, forward, min(0.0005 + vDepth * rim / slant * 5.0, 0.0035), 1.0), cover);
}
