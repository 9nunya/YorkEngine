#version 450

// Adds the half resolution reflections onto the opaque scene, after ambient
// occlusion and before the fog. Where the ray left the screen the sky map
// stood in, which the surface's image lighting already contains, so nothing is
// added there. On a hit that sky light is replaced: the pass adds what the ray
// found less the sky the surface already reflected (the sum may be negative
// per channel). How strongly a pixel mirrors and which sky it saw are worked
// out here for every pixel, so wet relief stays as sharp as the scene.

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D hits;

#include "ssr_common.glsl"
#include "sky_map.glsl"
#include "finite.glsl"

void main() {
    outColor = vec4(0.0);
    vec4 surface = textureLod(surfaceMap, vUv, 0.0);
    float strength = reflectionStrength(surface);
    if (strength <= 0.0)
        return;
    float d = textureLod(depthMap, vUv, 0.0).r;
    if (d >= 1.0)
        return;
    vec3 Nv = viewNormal(surface);
    vec3 origin = viewPosition(vUv, d);

    // The four half pixels around, as far as they lie on this surface: near
    // its plane and facing its way.
    vec2 halfSize = vec2(textureSize(hits, 0));
    vec2 place = vUv * halfSize - 0.5;
    vec2 base = floor(place);
    vec2 part = place - base;
    vec4 found = vec4(0.0);
    float total = 0.0;
    for (int k = 0; k < 4; ++k) {
        vec2 corner = vec2(k & 1, k >> 1);
        vec2 uv = (clamp(base + corner, vec2(0.0), halfSize - 1.0) + 0.5) / halfSize;
        vec4 tap = textureLod(hits, uv, 0.0);
        if (!isFinite(tap) || tap.a < 0.0)
            continue;
        // The pixel ssr.frag stood on for this one.
        vec2 there = (floor(uv / reflection.params.xy + 1.0e-3) + 0.5) * reflection.params.xy;
        float away = abs(dot(viewPosition(there, textureLod(depthMap, there, 0.0).r) - origin, Nv)) / -origin.z;
        float facing = clamp(dot(viewNormal(textureLod(surfaceMap, there, 0.0)), Nv), 0.0, 1.0);
        facing *= facing;
        facing *= facing;
        facing *= facing;
        vec2 near = mix(1.0 - part, part, corner);
        float weight = (near.x * near.y + 0.02) * facing * facing / (1.0 + away * 400.0);
        // A lone lamp glint among its neighbours would show as a block of
        // four pixels: the brighter a tap, the less it speaks for them.
        weight /= 1.0 + max(tap.r, max(tap.g, tap.b));
        found += tap * weight;
        total += weight;
    }
    if (total <= 1.0e-5 || found.a <= 0.0)
        return;
    found /= total;

    // The same prefiltered sky sample standard.frag added to the ambient, and
    // how much of it that let through here: this is what is replaced.
    vec3 worldRay = mat3(reflection.viewToWorld0.xyz, reflection.viewToWorld1.xyz,
                         reflection.viewToWorld2.xyz) * mirrorRay(normalize(origin), Nv);
    float maxMip = float(textureQueryLevels(skyMap) - 1);
    vec3 sky = textureLod(skyMap, skyMapUv(worldRay),
                          reflectionRoughness(surface) * max(maxMip - 1.0, 0.0)).rgb;
    float skyShare = floor(surface.b) / 15.0 * reflection.params.w;
    vec4 change = vec4(strength * (found.rgb - found.a * sky * skyShare), 0.0);
    outColor = isFinite(change) ? change : vec4(0.0);
}
