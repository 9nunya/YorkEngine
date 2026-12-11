#version 450

// The sky's radiance in every direction (sun and moonlight scattered by
// the air), before the sun/moon discs, stars and clouds. Rendered small
// each frame; its blurred mips light surfaces (diffuse and reflections).
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outRadiance;

#include "frame_uniforms.glsl"
#include "atmosphere.glsl"

void main() {
    vec3 dir = normalize(skyMapDirection(vUv));
    vec3 origin = planetPosition(ubo.cameraPosition.xyz);
    vec3 radiance = skyRadiance(origin, dir, normalize(ubo.sunDirection.xyz), ubo.sunDirection.w);
    radiance += skyRadiance(origin, dir, normalize(ubo.moonDirection.xyz), ubo.moonDirection.w);
    outRadiance = vec4(radiance, 1.0);
}
