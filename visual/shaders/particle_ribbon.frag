#version 450

// A ribbon: the trail of a particle (its edges fade) or the sweep of a blade
// (sharp and brightest along its tip's edge, breaking into streaks behind).
layout(location = 0) in vec4 vWorld;
layout(location = 1) in vec4 vColor;
layout(location = 2) in vec4 vLook;
layout(location = 3) in vec4 vLight;
layout(location = 0) out vec4 outColor;

#include "frame_uniforms.glsl"
#include "sky_map.glsl"
#include "fluid_stain.glsl"

layout(set = 0, binding = 1) uniform sampler2D shadowMap;
layout(set = 0, binding = 2) uniform sampler2D skyMap;
#include "lighting.glsl"
#include "particle_light.glsl"

void main() {
    float across = vWorld.w, along = clamp(vLook.z, 0.0, 1.0);
    float shape, bright = 1.0;
    if (vLook.x < 0.5) { // Soft
        shape = pow(1.0 - abs(across), 1.5) * (1.0 - along);
    } else if (vLook.x < 1.5) { // Blade
        float edge = 0.5 + 0.5 * across; // 0 its root, 1 its tip
        float streak = stainNoise(vec2(edge * 26.0 + vLook.y * 60.0, along * 2.2));
        shape = pow(edge, 1.6) * (1.0 - smoothstep(0.985, 1.0, edge)) * smoothstep(along * 1.15 - 0.2, along * 1.15 + 0.25, streak * 0.6 + edge * 0.5);
        shape *= pow(1.0 - along, 0.7);
        bright = 0.7 + 2.0 * smoothstep(0.86, 0.97, edge) * (1.0 - along);
    } else { // Wisp: smoke or aura drawn out
        float n = stainFbm(vec2(across * 1.6 + vLook.y * 40.0, along * 5.0 + vLook.y * 9.0));
        shape = smoothstep(0.0, 0.7, 1.0 - abs(across) + (n - 0.5) * 0.8) * (1.0 - along) * smoothstep(0.0, 0.12, along);
        shape *= 0.4 + n;
    }
    float alpha = clamp(shape, 0.0, 1.0) * vColor.a;
    if (alpha < 0.003)
        discard;
    vec3 lit = vLight.x > 0.0 ? mix(vec3(1.0), particleLight(vWorld.xyz), vLight.x) : vec3(1.0);
    outColor = vec4(vColor.rgb * bright * (lit * step(vLight.y, 0.0) + vLight.y) * alpha, alpha * (1.0 - vLook.w));
}
