#version 450

// Screen-space reflections at half resolution: what the mirror ray of every
// other pixel meets on screen. rgb is the light found there times how much of
// it counts (fading at the screen's edge), a that share. An a below 0 marks a
// pixel that does not reflect at all; ssr_apply.frag passes over those.

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

// The scene as lit so far, the opaque depth, the surface the pass reflects in
// (rg octahedral normal, b occlusion step + roughness, a reflectance).
layout(set = 0, binding = 0) uniform sampler2D sceneColor;

#include "ssr_common.glsl"
#include "finite.glsl"

const int kMaxSteps = 24;

// The uv of a view-space point, and its forward distance.
vec2 projectToUv(vec3 p, out float w) {
    w = -p.z;
    return vec2(0.5 + 0.5 * (reflection.projection.x * p.x / w - reflection.params2.z),
                0.5 - 0.5 * (reflection.projection.y * p.y / w - reflection.params2.w));
}

float interleavedGradientNoise(vec2 pixel, float frame) {
    pixel += 5.588238 * mod(frame, 64.0);
    return fract(52.9829189 * fract(dot(pixel, vec2(0.06711056, 0.00583715))));
}

void main() {
    // Half pixels lie between four of the scene's: stand on one of them.
    vec2 at = (floor(vUv / reflection.params.xy + 1.0e-3) + 0.5) * reflection.params.xy;
    vec4 surface = textureLod(surfaceMap, at, 0.0);
    float d = textureLod(depthMap, at, 0.0).r;
    // Leave before paying for a march nothing would show.
    if (reflectionStrength(surface) <= 0.0 || d >= 1.0) {
        outColor = vec4(0.0, 0.0, 0.0, -1.0);
        return;
    }
    float roughness = reflectionRoughness(surface);
    vec3 Nv = viewNormal(surface);
    vec3 origin = viewPosition(at, d);
    vec3 incident = normalize(origin);
    if (dot(Nv, -incident) <= 0.0) {
        outColor = vec4(0.0);
        return;
    }
    vec3 ray = mirrorRay(incident, Nv);
    vec3 surfacePoint = origin;
    origin += Nv * (0.004 - origin.z * 0.0015);

    // Only as far as the ray stays in front of the near plane.
    float maxDistance = max(reflection.params2.y, 1.0);
    if (ray.z > 1.0e-5)
        maxDistance = min(maxDistance, (-0.05 - origin.z) / ray.z);
    vec3 end = origin + ray * maxDistance;
    float w0 = -origin.z;
    float w1 = -end.z;
    if (w1 <= 0.05) {
        outColor = vec4(0.0);
        return;
    }
    float unused;
    vec2 endUv = projectToUv(end, unused);
    vec2 startUv = projectToUv(origin, unused);

    // Leave the march where it leaves the screen; a ray that ends in sky has
    // no better answer than the sky light already there.
    vec2 delta = endUv - startUv;
    float exit = 1.0;
    if (delta.x > 1.0e-6)
        exit = min(exit, (1.0 - startUv.x) / delta.x);
    else if (delta.x < -1.0e-6)
        exit = min(exit, -startUv.x / delta.x);
    if (delta.y > 1.0e-6)
        exit = min(exit, (1.0 - startUv.y) / delta.y);
    else if (delta.y < -1.0e-6)
        exit = min(exit, -startUv.y / delta.y);
    if (exit <= 0.0) {
        outColor = vec4(0.0);
        return;
    }

    // A step every couple of pixels: enough resolution for edges without
    // marching the full screen at every raggedly grazing angle.
    float pixels = length(delta * exit / reflection.params.xy);
    int steps = int(clamp(pixels / 2.0, 8.0, float(kMaxSteps)));
    float jitter = interleavedGradientNoise(gl_FragCoord.xy, reflection.params.z);
    float invW0 = 1.0 / w0;
    float invW1 = 1.0 / w1;
    float previous = 0.0;
    float previousW = w0;

    for (int i = 0; i < steps; ++i) {
        float s = (float(i) + jitter) / float(steps) * exit;
        vec2 uv = mix(startUv, endUv, s);
        // Perspective-correct: 1 / w is linear in screen space.
        float w = 1.0 / mix(invW0, invW1, s);
        float sceneDepth = textureLod(depthMap, uv, 0.0).r;
        if (sceneDepth >= 1.0) {
            previous = s;
            previousW = w;
            continue;
        }
        float sceneW = forwardDepth(sceneDepth);
        float gap = w - sceneW;
        float bias = 0.02 + sceneW * 0.0015;
        float thickness = min(max(0.3, sceneW * 0.02), 4.0);
        // The ray went behind something within this step. A long step passes
        // a wall by more than any thickness, so where the step began counts.
        if (gap > bias && min(previousW, w) < sceneW + thickness) {
            // Refine the crossing between the last clear step and this one.
            float lo = previous;
            float hi = s;
            for (int r = 0; r < 5; ++r) {
                float mid = 0.5 * (lo + hi);
                float midScene = textureLod(depthMap, mix(startUv, endUv, mid), 0.0).r;
                float midW = 1.0 / mix(invW0, invW1, mid);
                if (midScene < 1.0 && midW - forwardDepth(midScene) > bias)
                    hi = mid;
                else
                    lo = mid;
            }
            vec2 hitUv = mix(startUv, endUv, hi);
            // Truly there, and not the flat ground the ray set out from.
            float foundDepth = textureLod(depthMap, hitUv, 0.0).r;
            vec3 found = viewPosition(hitUv, foundDepth);
            float behind = 1.0 / mix(invW0, invW1, hi) + found.z;
            if (foundDepth >= 1.0 || behind > thickness || dot(found - surfacePoint, Nv) < 0.015 - surfacePoint.z * 0.002) {
                previous = s;
                previousW = w;
                continue;
            }
            vec2 edge = smoothstep(vec2(0.0), vec2(0.02), hitUv) *
                        (1.0 - smoothstep(vec2(0.98), vec2(1.0), hitUv));
            float fade = edge.x * edge.y;
            // A rough surface gathers a cone of the scene, wider the further
            // the ray went. A lamp in it is held back, or a few taps of so
            // bright a spot sparkle instead of glowing.
            float hitW = 1.0 / mix(invW0, invW1, hi);
            vec3 hitPoint = origin + ray * ((hitW - w0) / (abs(ray.z) > 1.0e-3 ? -ray.z : 1.0e-3));
            float travelled = min(abs(ray.z) > 1.0e-3 ? distance(hitPoint, origin) : 5.0, maxDistance);
            float cone = roughness * roughness * travelled * reflection.projection.y * 0.5 / hitW;
            float spin = jitter * 6.2831853;
            vec3 hit = vec3(0.0);
            const int taps = 4;
            for (int k = 0; k < taps; ++k) {
                float r = sqrt((float(k) + 0.5) / float(taps)) * min(cone, 0.08);
                float a = float(k) * 2.3999632 + spin;
                // Reflections off flat ground stretch up the screen.
                vec2 offset = vec2(cos(a) * 0.5 * reflection.projection.x / reflection.projection.y, sin(a)) * r;
                vec3 tap = finiteRadiance(textureLod(sceneColor, hitUv + offset, 0.0).rgb);
                hit += tap * min(1.0, 12.0 / max(max(tap.r, tap.g), max(tap.b, 1.0e-4)));
            }
            hit /= float(taps);
            outColor = vec4(hit * fade, fade);
            return;
        }
        previous = s;
        previousW = w;
    }
    // No hit: the sky light already on the surface stays as it is.
    outColor = vec4(0.0);
}
