#version 450

// How much liquid each pixel looks through (pass 1 of fluid_particle.vert):
// every drop adds the length of the ray inside its ellipsoid in front of the
// opaque scene (additive blending), metres. A drop drawn bigger than it is
// (a far one) adds proportionally less, so its volume stays its own.
#include "frame_uniforms.glsl"
#include "fluid_impostor.glsl"

layout(set = 2, binding = 0) uniform sampler2D opaqueDistance;

layout(location = 0) out float outThickness;

void main() {
    float front, back;
    vec3 normal;
    if (!impostorHit(front, back, normal))
        discard;
    float opaque = texelFetch(opaqueDistance, ivec2(gl_FragCoord.xy), 0).r;
    float chord = (min(back, opaque) - front) * length(vRay);
    if (chord <= 0.0)
        discard;
    outThickness = chord * vShrink;
}
