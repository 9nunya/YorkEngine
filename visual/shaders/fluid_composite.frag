#version 450

// The liquid's filtered surface shaded into the HDR scene, before the fog
// (fluid renderer). From the filtered forward distance: the world position
// and the normal (per axis from the one-sided difference of smaller
// magnitude, so an edge or a drop in front does not bend it), and how far
// that normal can be trusted here: not where the liquid thins to nothing,
// nor across a depth break or at a grazing slope steeper than the surface
// could hold. The colour is fluid_shading.glsl's; the edge fades into what
// is behind as the liquid thins out. Writes the surface's depth into the
// scene depth, so the fog, depth of field and TAA see the liquid.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

#include "frame_uniforms.glsl"
#include "screen.glsl"
#include "sky_map.glsl"

layout(set = 0, binding = 1) uniform sampler2D shadowMap;
layout(set = 0, binding = 2) uniform sampler2D skyMap;

#include "lighting.glsl"
#include "fluid_constants.glsl"
#include "fluid_shading.glsl"

// The NDC depth of a point `forward` metres in front of the camera.
float depthAtDistance(float forward) {
    return (ubo.projection[3][2] - ubo.projection[2][2] * forward) / forward;
}

vec3 worldAt(vec2 uv, float forward) {
    return worldFromDepth(uv, depthAtDistance(forward));
}

// The surface's world-space slope one pixel along `step`, from whichever
// side lies closer in depth. `difference` is that side's distance change
// (m), 1e30 when neither side has liquid.
vec3 slope(ivec2 pixel, vec2 uv, vec3 P, float forward, ivec2 step, out float difference) {
    float a = texelFetch(surfaceDistance, pixel + step, 0).r;
    float b = texelFetch(surfaceDistance, pixel - step, 0).r;
    vec2 texel = vec2(step) * c.screen.xy;
    bool hasA = a > 0.0;
    bool hasB = b > 0.0;
    if (hasA && (!hasB || abs(a - forward) <= abs(b - forward))) {
        difference = abs(a - forward);
        return worldAt(uv + texel, a) - P;
    }
    if (hasB) {
        difference = abs(b - forward);
        return P - worldAt(uv - texel, b);
    }
    difference = 1.0e30;
    return vec3(0.0);
}

void main() {
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    float forward = texelFetch(surfaceDistance, pixel, 0).r;
    if (forward <= 0.0)
        discard;
    // A small drop on its own is drawn as a sprite instead.
    if (c.surface.w * c.screen.z / forward < c.screen.w && isolatedDrop(pixel))
        discard;
    float thickness = texelFetch(thicknessMap, pixel, 0).r;
    vec3 P = worldAt(vUv, forward);
    vec3 V = normalize(ubo.cameraPosition.xyz - P);
    float differenceX, differenceY;
    vec3 sx = slope(pixel, vUv, P, forward, ivec2(1, 0), differenceX);
    vec3 sy = slope(pixel, vUv, P, forward, ivec2(0, 1), differenceY);
    vec3 N = cross(sy, sx);
    N = dot(N, N) > 1.0e-20 ? normalize(N) : V;
    if (dot(N, V) < 0.0)
        N = -N;

    // The normal's confidence: the liquid's depth here against a drop's
    // radius, and the steepest one-sided step against one pixel's width at
    // this distance (beyond ~80 degrees it is an edge, not a slope).
    float radius = max(c.surface.w, 1.0e-4);
    float pixelWidth = forward / c.screen.z;
    float steepness = max(differenceX, differenceY) / pixelWidth;
    float confidence = smoothstep(0.0, radius, thickness) * (1.0 - smoothstep(4.0, 12.0, steepness));
    N = normalize(mix(V, N, max(confidence, 0.05)));

    vec3 color = shadeLiquid(vUv, P, N, V, forward, thickness, confidence);
    // Thin to nothing at the edge: the liquid fades into what is behind.
    float edge = smoothstep(0.0, 0.25 * radius, thickness);
    vec3 behind = texture(sceneColor, clamp(vUv, c.copied.xy, c.copied.zw)).rgb;
    outColor = vec4(mix(behind, color, edge), 1.0);
    gl_FragDepth = depthAtDistance(forward);
}
