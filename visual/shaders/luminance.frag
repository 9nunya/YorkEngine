#version 450

// What the eye adapts to: the light reaching it from the whole picture,
// whether a lamp's own or a lit wall's. Averaged down to one texel by blits.
//
// The mean is of luminance to the power 0.75 (PostProcess undoes the power).
// A mean of the logarithm lets a dark room outvote the lit men and walls in
// it, and those then burn out; a plain mean lets one bulb black out the rest.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outPower;

layout(set = 0, binding = 0) uniform sampler2D scene;

layout(push_constant) uniform Meter {
    // xy: one texel of this target in uv, z: the most a point counts for.
    vec4 params;
} meter;

#include "finite.glsl"

void main() {
    // Nine taps over the texel, or a small bright thing comes and goes as it
    // crosses the grid.
    float sum = 0.0;
    for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x) {
            vec3 c = finiteRadiance(texture(scene, vUv + vec2(x, y) * meter.params.xy / 3.0).rgb);
            sum += pow(max(min(dot(c, vec3(0.2126, 0.7152, 0.0722)), meter.params.z), 1.0e-6), 0.75);
        }
    // What is looked at counts for more than the corners; 1 on average.
    vec2 middle = 6.0 * vUv * (1.0 - vUv);
    outPower = vec4(sum / 9.0 * mix(1.0, middle.x * middle.y, 0.5), 0.0, 0.0, 1.0);
}
