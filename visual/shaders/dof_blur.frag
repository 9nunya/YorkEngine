#version 450

// Half resolution bokeh gather: a golden-angle disc sized by this pixel's
// circle of confusion. A sample only counts if it is itself blurred at
// least that far, so sharp foreground does not smear into the background.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

#include "cinematic.glsl"

void main() {
    vec4 centre = textureLod(primary, vUv, 0.0);
    float radius = centre.a * cinematic.amounts.z;
    if (radius * (1.0 / cinematic.extra.w) < 0.5) {
        outColor = centre;
        return;
    }
    const int taps = 32;
    const float golden = 2.39996323;
    vec3 sum = centre.rgb;
    float total = 1.0;
    vec2 scale = vec2(radius / cinematic.sun.w, radius);
    for (int i = 1; i < taps; ++i) {
        float r = sqrt(float(i) / float(taps));
        float angle = float(i) * golden;
        vec2 offset = vec2(cos(angle), sin(angle)) * r;
        vec4 tap = textureLod(primary, vUv + offset * scale, 0.0);
        float weight = smoothstep(r - 0.15, r, tap.a / max(centre.a, 1e-4));
        // Bright highlights make the bokeh discs.
        weight *= 1.0 + 0.6 * clamp(dot(tap.rgb, vec3(0.3, 0.59, 0.11)) - 1.0, 0.0, 4.0);
        sum += tap.rgb * weight;
        total += weight;
    }
    outColor = vec4(sum / total, centre.a);
}
