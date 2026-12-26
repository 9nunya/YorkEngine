#version 450

// A length of a liquid thread (fluid_thread.vert): where the view ray passes
// nearest the line from A to B, the body's radius there says whether it is
// met, how deep it is and how it faces. Lit like every liquid
// (fluid_shading.glsl), with the depth it really has. Its outline is
// antialiased, and a thread thinner than a pixel is drawn a pixel wide in
// the share it covers, so a fine one stays a fine unbroken line far away.
layout(location = 0) in vec3 vRay;
layout(location = 1) flat in vec4 vA;
layout(location = 2) flat in vec4 vB;
layout(location = 3) flat in vec2 vNeck;
layout(location = 0) out vec4 outColor;

#include "frame_uniforms.glsl"
#include "sky_map.glsl"

layout(set = 0, binding = 1) uniform sampler2D shadowMap;
layout(set = 0, binding = 2) uniform sampler2D skyMap;

#include "lighting.glsl"
#include "fluid_constants.glsl"
#include "fluid_shading.glsl"

float depthAtDistance(float forward) {
    return (ubo.projection[3][2] - ubo.projection[2][2] * forward) / forward;
}

void main() {
    vec3 ray = normalize(vRay);
    vec3 ab = vB.xyz - vA.xyz;
    float len2 = max(dot(ab, ab), 1.0e-12);
    // Nearest points of the ray (from the eye) and the segment.
    float rd = dot(ray, ab);
    float ra = dot(vA.xyz, ray);
    float sa = dot(vA.xyz, ab);
    float denominator = len2 - rd * rd;
    float s = denominator > 1.0e-6 * len2 ? clamp((ra * rd - sa) / denominator, 0.0, 1.0) : 0.0;
    vec3 axis = vA.xyz + ab * s;
    float t = dot(axis, ray);
    vec3 away = ray * t - axis;
    float d = length(away);
    // Thick at the ends, drawn in to the neck between them.
    float ends = mix(vA.w, vB.w, s);
    float inward = 4.0 * s * (1.0 - s);
    float radius = mix(ends, min(vNeck.x, ends), inward * inward * (2.0 - inward));
    float forward0 = t * -ray.z;
    float pixel = forward0 / c.screen.z;
    float drawn = max(radius, 0.6 * pixel);
    float cover = clamp((drawn - d) / pixel + 0.5, 0.0, 1.0) * min(radius / drawn, 1.0);
    if (cover <= 0.004)
        discard;
    float half_ = sqrt(max(drawn * drawn - d * d, 0.0));
    float forward = (t - half_) * -ray.z;
    if (forward >= texelFetch(opaqueDistance, ivec2(gl_FragCoord.xy), 0).r + 0.002)
        discard;
    mat3 toWorld = transpose(mat3(ubo.view));
    vec3 normal = normalize(away - ray * max(half_, 0.4 * drawn));
    vec3 N = toWorld * normal;
    vec3 P = ubo.cameraPosition.xyz + toWorld * (ray * (t - half_));
    vec3 V = -(toWorld * ray);
    float confidence = smoothstep(0.6, 3.0, drawn / pixel);
    // (Never edge on: its rim would mirror the sky as a pale outline.)
    // Light crosses a drop many times over before it leaves: it is darker
    // than a film as deep.
    float chord = 2.0 * half_ * 1.8 + 0.0006;
    outColor = vec4(shadeLiquid(gl_FragCoord.xy * c.screen.xy, P, N, V, forward, chord, confidence), cover);
    gl_FragDepth = depthAtDistance(max(forward, 1.0e-3));
}
