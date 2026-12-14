#version 450

// A drop too small on screen for the filtered surface (pass 2 of
// fluid_particle.vert) and on its own (isolatedDrop), drawn as the analytic
// ellipsoid it is: its own normal and depth per pixel, depth tested against
// (and written into) the scene with the surface already in it, and shaded
// like the surface (fluid_shading.glsl). Its thickness is the liquid's there
// (a pool of far drops stays as dark as a pool) or at least its own chord;
// the normal's confidence follows how many pixels the drop covers.
layout(location = 0) out vec4 outColor;

#include "frame_uniforms.glsl"
#include "sky_map.glsl"

layout(set = 0, binding = 1) uniform sampler2D shadowMap;
layout(set = 0, binding = 2) uniform sampler2D skyMap;

#include "lighting.glsl"
#include "fluid_constants.glsl"
#include "fluid_impostor.glsl"
#include "fluid_shading.glsl"

void main() {
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    float front, back;
    vec3 normalView;
    // Inside a body of liquid the surface draws it.
    if (!impostorHit(front, back, normalView) || !isolatedDrop(pixel))
        discard;
    float forward = max(front, 1.0e-3);
    mat3 toWorld = transpose(mat3(ubo.view));
    vec3 N = normalize(toWorld * normalView);
    vec3 P = ubo.cameraPosition.xyz + toWorld * (vRay * forward);
    vec3 V = normalize(ubo.cameraPosition.xyz - P);
    float chord = (back - front) * length(vRay) * vShrink;
    float thickness = max(texelFetch(thicknessMap, pixel, 0).r, chord);
    float pixels = vWidth * c.screen.z / forward;
    float confidence = smoothstep(0.5, 3.0, pixels);
    vec2 uv = gl_FragCoord.xy * c.screen.xy;
    outColor = vec4(shadeLiquid(uv, P, N, V, forward, thickness, confidence), 1.0);
    gl_FragDepth = depthAtDistance(forward);
}
