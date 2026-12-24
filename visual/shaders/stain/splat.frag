#version 450

// Lays this frame's impacts into a stain atlas (StainAtlases). The mesh is
// drawn in uv0 space, so each fragment is one atlas texel at a point of the
// surface; every impact near that point adds a soft, irregular patch.
// Colour is premultiplied by coverage and blended "over" what is there;
// wetness is blended with max.
layout(location = 0) in vec3 vPosition;
layout(location = 1) in vec3 vNormal;

struct Impact {
    vec4 pointRadius; // centre (metres, model space scaled), radius (m)
    vec4 colorAmount; // linear albedo, coverage added at the centre
    vec4 wetSeed;     // x wetness, y noise seed
    vec4 dryParams;   // x residue left once dry, y clot, z dry rate (share of 0.1 per second)
};

layout(std430, set = 0, binding = 0) readonly buffer Impacts {
    Impact impacts[];
};

layout(push_constant) uniform Splat {
    vec4 scale;
    uvec4 range; // x first impact, y impact count
} splat;

layout(location = 0) out vec4 outColor;
layout(location = 1) out vec4 outWet;

float hash13(vec3 p) {
    p = fract(p * 0.1031);
    p += dot(p, p.zyx + 31.32);
    return fract((p.x + p.y) * p.z);
}

// Smooth value noise, 0..1.
float valueNoise(vec3 p) {
    vec3 i = floor(p);
    vec3 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = mix(hash13(i), hash13(i + vec3(1, 0, 0)), f.x);
    float b = mix(hash13(i + vec3(0, 1, 0)), hash13(i + vec3(1, 1, 0)), f.x);
    float c = mix(hash13(i + vec3(0, 0, 1)), hash13(i + vec3(1, 0, 1)), f.x);
    float d = mix(hash13(i + vec3(0, 1, 1)), hash13(i + vec3(1, 1, 1)), f.x);
    return mix(mix(a, b, f.y), mix(c, d, f.y), f.z);
}

void main() {
    bool hasNormal = dot(vNormal, vNormal) > 1.0e-12;
    vec3 n = hasNormal ? normalize(vNormal) : vec3(0.0);
    vec3 color = vec3(0.0);
    float coverage = 0.0;
    float wet = 0.0;
    vec3 dry = vec3(0.0);
    for (uint i = 0u; i < splat.range.y; ++i) {
        Impact impact = impacts[splat.range.x + i];
        float radius = max(impact.pointRadius.w, 1.0e-5);
        vec3 toImpact = impact.pointRadius.xyz - vPosition;
        // Noise can shrink the edge distance by at most 30%. Reject
        // the rest of the UV chart before evaluating either octave.
        if (dot(toImpact, toImpact) > 2.05 * radius * radius)
            continue;
        float distance = length(toImpact);
        // A ragged edge: the distance is stretched or shrunk by two octaves
        // of noise a third and a tenth of the radius across.
        vec3 q = vPosition / radius + impact.wetSeed.y * 17.0;
        float noise = valueNoise(q * 3.0) * 0.65 + valueNoise(q * 10.0) * 0.35;
        float edge = distance / radius * (1.0 + 0.6 * (noise - 0.5));
        float falloff = clamp(1.0 - edge, 0.0, 1.0);
        falloff = falloff * falloff * (3.0 - 2.0 * falloff);
        // The surface is drawn in uv space, so the far side of a thin limb
        // at the same distance is drawn too: only texels facing the impact
        // (or seeing it along the surface) take it.
        if (hasNormal && distance > 1.0e-5)
            falloff *= smoothstep(-0.3, 0.0, dot(n, toImpact / distance));
        if (falloff <= 0.0)
            continue;
        float added = clamp(impact.colorAmount.w * falloff, 0.0, 1.0);
        color = impact.colorAmount.rgb * added + color * (1.0 - added);
        coverage = added + coverage * (1.0 - added);
        float laid = impact.wetSeed.x * falloff;
        // How it dries is the strongest laid here's (the wetness image blends
        // with max, so a texel keeps the highest of each channel across
        // impacts).
        if (laid > 0.0 || added > 0.0)
            dry = max(dry, impact.dryParams.xyz);
        wet = max(wet, laid);
    }
    if (coverage <= 0.0 && wet <= 0.0)
        discard;
    outColor = vec4(color, coverage);
    outWet = vec4(wet, dry);
}
