#version 450

// A spray droplet (fluid_spray.vert): the analytic ellipsoid ray-cast per
// pixel, its own normal and depth, depth tested against (and written into)
// the scene with the liquid's surface already in it, and shaded like the
// surface (fluid_shading.glsl) through its own chord, but never less than
// kOpticalDepth: the liquid's extinction is set for pools and streams (a few
// millimetres deep), under which a droplet's fraction of a millimetre would
// be as clear as glass, where real blood is opaque red at a tenth of that
// and a water droplet scatters white. A droplet under
// a pixel is drawn a pixel wide (fluid_ellipsoid_quad.glsl) and keeps that
// pixel only in the share of frames and neighbours its true size covers
// (vShrink, against a per-pixel threshold that moves every frame, c.narrow.x,
// so TAA averages it), so a fine mist reads as a haze of the right density
// instead of a field of whole-pixel dots.
layout(location = 0) out vec4 outColor;

#include "frame_uniforms.glsl"
#include "sky_map.glsl"

layout(set = 0, binding = 1) uniform sampler2D shadowMap;
layout(set = 0, binding = 2) uniform sampler2D skyMap;

#include "lighting.glsl"
#include "fluid_constants.glsl"
#include "fluid_impostor.glsl"
#include "fluid_shading.glsl"

const float kOpticalDepth = 0.004; // m

// Interleaved gradient noise: a well spread threshold per pixel, shifted
// each frame (Jimenez's temporal offset).
float threshold(vec2 pixel) {
    pixel += 5.588238 * c.narrow.x;
    return fract(52.9829189 * fract(dot(pixel, vec2(0.06711056, 0.00583715))));
}

void main() {
    float front, back;
    vec3 normalView;
    if (!impostorHit(front, back, normalView))
        discard;
    // The share of the drawn outline the true droplet covers.
    float covered = pow(clamp(vShrink, 0.0, 1.0), 2.0 / 3.0);
    if (covered < 1.0 && threshold(gl_FragCoord.xy) >= covered)
        discard;
    float forward = max(front, 1.0e-3);
    mat3 toWorld = transpose(mat3(ubo.view));
    vec3 N = normalize(toWorld * normalView);
    vec3 P = ubo.cameraPosition.xyz + toWorld * (vRay * forward);
    vec3 V = normalize(ubo.cameraPosition.xyz - P);
    float chord = (back - front) * length(vRay) * min(vShrink, 1.0);
    float pixels = vWidth * c.screen.z / forward;
    float confidence = smoothstep(0.5, 3.0, pixels);
    vec2 uv = gl_FragCoord.xy * c.screen.xy;
    outColor = vec4(shadeLiquid(uv, P, N, V, forward, max(chord, kOpticalDepth), confidence), 1.0);
    gl_FragDepth = depthAtDistance(forward);
}
