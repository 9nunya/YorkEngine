#version 450

// What a particle looks like, drawn from its kind, seed and age, so no two
// puffs or chips are the same and none needs a texture. Premultiplied: it
// covers what is behind by alpha, or only adds light to it, or in between.
layout(location = 0) in vec2 vUv;
layout(location = 1) in vec3 vWorld;
layout(location = 2) flat in vec4 vColor;
layout(location = 3) flat in vec4 vLook;
layout(location = 4) flat in vec4 vLight;
layout(location = 5) flat in float vAspect;
layout(location = 0) out vec4 outColor;

#include "frame_uniforms.glsl"
#include "screen.glsl"
#include "sky_map.glsl"
#include "fluid_stain.glsl"

layout(set = 0, binding = 1) uniform sampler2D shadowMap;
layout(set = 0, binding = 2) uniform sampler2D skyMap;
#include "lighting.glsl"
layout(set = 1, binding = 0) uniform sampler2D sceneDepth;
#include "particle_light.glsl"

layout(push_constant) uniform Screen { vec4 params; } screen_; // xy 1 / target size

float sdSegment(vec2 p, vec2 a, vec2 b) {
    vec2 q = p - a, d = b - a;
    return length(q - d * clamp(dot(q, d) / dot(d, d), 0.0, 1.0));
}

void main() {
    int kind = int(vLook.x + 0.5);
    float seed = vLook.y, age = vLook.z;
    vec2 p = vUv;
    float r = length(p);
    vec2 far_ = vec2(seed * 71.3, seed * 37.9);
    float shape = 0.0;   // how much of it is here
    float bright = 1.0;  // and how light
    vec3 tint = vColor.rgb;
    if (kind == 0) { // Soft: a glow
        shape = pow(max(1.0 - r, 0.0), 2.0);
    } else if (kind == 1 || kind == 2) { // Smoke, Dust: billows that open as they age
        float n = stainFbm(p * (kind == 1 ? 1.7 : 2.6) + far_ + age * 0.6);
        float m = stainFbm(p * 4.3 - far_ - age * 0.9);
        float body = 1.0 - smoothstep(0.25, 1.0, r + (n - 0.5) * 0.9);
        shape = body * smoothstep(age * 0.55 - 0.15, age * 0.55 + 0.45, n * 0.65 + m * 0.35 + 0.12);
        bright = 0.72 + 0.5 * n + 0.18 * p.y;
    } else if (kind == 3) { // Spark: a hot line, white in its middle
        float across = abs(p.x), along = abs(p.y);
        shape = pow(max(1.0 - across, 0.0), 3.0) * (1.0 - smoothstep(0.55, 1.0, along));
        tint = mix(tint, vec3(1.0, 0.95, 0.85) * max(tint.r, max(tint.g, tint.b)), pow(max(1.0 - across * 1.6, 0.0), 3.0) * (1.0 - age));
    } else if (kind == 4) { // Droplet: a clear bead, a tail when it flies
        vec2 q = vec2(p.x, p.y * vAspect);
        float tail = clamp((q.y + vAspect) / (2.0 * vAspect), 0.0, 1.0);
        float half_ = mix(0.25, 0.9, pow(tail, 0.7));
        float d = sdSegment(q, vec2(0.0, -vAspect + 0.4), vec2(0.0, vAspect - 1.0));
        shape = 1.0 - smoothstep(half_ - fwidth(d) * 1.5, half_, d);
        float glint = 1.0 - smoothstep(0.0, 0.28, length(q - vec2(-0.3, vAspect - 1.0 + 0.25)));
        bright = 0.65 + 0.35 * smoothstep(0.0, 0.8, d) + 2.2 * glint;
        shape *= 0.45 + 0.55 * smoothstep(0.2, 0.85, d) + glint;
    } else if (kind == 5) { // Mist: a cloud of specks too fine to see one by one
        float n = stainNoise(p * 9.0 + far_ * 3.0), m = stainNoise(p * 21.0 - far_);
        shape = (1.0 - smoothstep(0.15, 1.0, r)) * (0.25 + 0.75 * smoothstep(0.42, 0.8, n * 0.6 + m * 0.4));
    } else if (kind == 6) { // Chip: a splinter with flat faces
        float a = atan(p.y, p.x);
        float sides = 3.0 + floor(seed * 3.99);
        float turn = 6.2831853 / sides;
        float edge = 0.62 + 0.3 * stainNoise(vec2(floor(a / turn + 9.0) * 3.1, seed * 50.0));
        float d = r * cos(mod(a + 6.2831853, turn) - 0.5 * turn);
        shape = 1.0 - smoothstep(edge * 0.7 - fwidth(d), edge * 0.7, d);
        bright = 0.7 + 0.6 * stainNoise(vec2(floor(a / turn + 9.0), seed * 9.0));
    } else if (kind == 7) { // Leaf, Grass blade
        float width = (1.0 - p.y * p.y) * mix(0.16, 0.55, seed);
        float d = abs(p.x + 0.18 * (p.y * p.y - 0.3)) - width;
        shape = 1.0 - smoothstep(-fwidth(d), 0.0, d);
        bright = 0.8 + 0.4 * step(0.0, p.x) - 0.35 * (1.0 - smoothstep(0.0, 0.05, abs(p.x)));
    } else if (kind == 8) { // Flame: a tongue licking up, holes opening in it
        vec2 q = vec2(p.x, p.y * 0.8);
        float n = stainFbm(vec2(q.x * 2.2, q.y * 1.4 - age * 3.0) + far_);
        float taper = 1.0 - smoothstep(-0.8, 1.0, q.y);
        float d = abs(q.x + (n - 0.5) * 0.7 * (q.y + 0.8)) / (0.15 + 0.75 * taper);
        shape = (1.0 - smoothstep(0.2, 1.0, d)) * smoothstep(-1.0, -0.6, p.y) * (1.0 - smoothstep(0.4, 1.0, p.y)) *
                smoothstep(age * 0.8, age * 0.8 + 0.3, n + 0.25);
        bright = 0.6 + 1.6 * (1.0 - smoothstep(0.0, 0.5, d)) * taper;
    } else if (kind == 9) { // Ring: a shock going out
        float n = stainFbm(vec2(atan(p.y, p.x) * 1.5, 0.0) + far_);
        float width = mix(0.24, 0.04, age);
        shape = (1.0 - smoothstep(0.0, width, abs(r - 0.82))) * (0.5 + n);
    } else if (kind == 10) { // Flash: a burst with uneven rays
        float a = atan(p.y, p.x);
        float rays = 0.35 + 0.65 * pow(stainNoise(vec2(a * 2.2 + seed * 40.0, seed * 7.0)), 1.5);
        shape = pow(max(1.0 - r / rays, 0.0), 1.3);
        bright = 1.0 + 2.5 * pow(max(1.0 - r * 2.2, 0.0), 2.0);
    } else { // Star: a glint of four points
        shape = max(pow(max(1.0 - r, 0.0), 4.0), 0.0) + 0.035 / (abs(p.x) * 22.0 + 0.05) * pow(max(1.0 - abs(p.y), 0.0), 3.0) +
                0.035 / (abs(p.y) * 22.0 + 0.05) * pow(max(1.0 - abs(p.x), 0.0), 3.0);
    }
    float alpha = clamp(shape, 0.0, 1.0) * vColor.a;
    if (alpha < 0.003)
        discard;
    // Into a surface it fades, over its softness, instead of being cut by it.
    if (vLight.z > 0.0) {
        vec3 behind = worldFromDepth(gl_FragCoord.xy * screen_.params.xy, texelFetch(sceneDepth, ivec2(gl_FragCoord.xy), 0).r);
        float gap = distance(behind, ubo.cameraPosition.xyz) - distance(vWorld, ubo.cameraPosition.xyz);
        alpha *= clamp(gap / vLight.z, 0.0, 1.0);
        // And as the camera goes through it.
        alpha *= smoothstep(0.05, 0.05 + 4.0 * vLight.z, distance(vWorld, ubo.cameraPosition.xyz));
    }
    vec3 lit = vLight.x > 0.0 ? mix(vec3(1.0), particleLight(vWorld), vLight.x) : vec3(1.0);
    vec3 color = tint * bright * (lit * step(vLight.y, 0.0) + vLight.y);
    outColor = vec4(color * alpha, alpha * (1.0 - vLook.w));
}
