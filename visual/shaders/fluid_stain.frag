#version 450

// One liquid stain laid on the scene (fluid renderer's surface layer): the
// opaque surface under this pixel, found from the depth, is taken into the
// stain's own space, and if it is the surface the stain lies on, the film's
// thickness there is added to the liquid's film image:
//   r  metres of liquid (overlapping stains keep the deepest: one film)
//   g  metres times dryness (the composite reads dryness as g / r)
//   b  coverage, antialiased at the outline
layout(location = 0) flat in vec4 vPositionRadius;
layout(location = 1) flat in vec4 vNormalThickness;
layout(location = 2) flat in vec4 vAlongElongation;
layout(location = 3) flat in vec4 vParams;

layout(location = 0) out vec4 outFilm;

#include "frame_uniforms.glsl"
#include "screen.glsl"
#include "fluid_stain.glsl"

layout(set = 1, binding = 0) uniform sampler2D sceneDepth;

layout(push_constant) uniform Stain {
    vec4 params; // xy 1 / target size
} stain;

void main() {
    float depth = texelFetch(sceneDepth, ivec2(gl_FragCoord.xy), 0).r;
    vec3 world = worldFromDepth(gl_FragCoord.xy * stain.params.xy, depth);
    // Nothing is discarded until the end: the derivatives below need the
    // whole quad.
    vec3 facing = cross(dFdx(world), dFdy(world));

    vec3 n = normalize(vNormalThickness.xyz);
    vec3 a = normalize(vAlongElongation.xyz - n * dot(vAlongElongation.xyz, n));
    vec3 b = cross(n, a);
    vec3 rel = world - vPositionRadius.xyz;
    float radius = vPositionRadius.w;
    // Only on the surface it lies on: near its plane, and facing its way
    // (not a leg standing in it, nor the side of a step).
    float height = dot(rel, n);
    bool keep = depth < 1.0 && abs(height) <= 0.03 + radius * 0.15
             && (dot(facing, facing) <= 1.0e-20 || abs(dot(normalize(facing), n)) >= 0.55);

    vec2 q = vec2(dot(rel, b), dot(rel, a));
    float elongation = max(vAlongElongation.w, 1.0);
    float seed = vParams.x;
    float dryness = vParams.y;
    float run = vParams.z;
    float splash = vParams.w;
    float film = vNormalThickness.w;

    float pool;
    float inside = stainBody(q, radius, elongation, seed, splash, pool);
    float bodyInside = inside;
    inside = max(inside, stainSatellites(q, radius, elongation, seed, splash));
    float bead = 0.0;
    vec3 down = vec3(0.0, -1.0, 0.0) + n * n.y;
    if (run > 0.0 && dot(down, down) > 1.0e-6) {
        down = normalize(down);
        float runs = stainRuns(q, vec2(dot(down, b), dot(down, a)), radius, run, seed, bead);
        inside = max(inside, runs);
    }
    // Antialiased outline: a pixel's worth of metres either side of it.
    float pixel = max(fwidth(inside), 1.0e-5);
    float cover = clamp(inside / pixel + 0.5, 0.0, 1.0);
    if (!keep || cover <= 0.0)
        discard;

    // The film: rounding up from nothing at the edge (the meniscus), a pool
    // deepest in its middle, a bead swollen. Drying draws the solids out to
    // the rim (a coffee ring) and leaves the middle thinner.
    float meniscus = max(film * 1.5, 0.0008);
    float rise = smoothstep(0.0, meniscus, max(inside, 0.0));
    float depthShape = bodyInside > 0.0 ? 0.75 + 0.5 * pool : 0.8;
    float ring = exp(-max(inside, 0.0) / max(radius * 0.08, 0.001));
    float dried = mix(1.0, 0.55 + 1.6 * ring, dryness);
    float thickness = film * rise * depthShape * dried * (1.0 + bead * 1.2);
    // Grain in the film, so a pool's depth (and so its colour) is not flat.
    thickness *= 0.92 + 0.16 * stainNoise(q / max(radius, 0.005) * 1.6 + seed * 50.0);
    thickness *= cover;
    outFilm = vec4(thickness, thickness * dryness, cover, 0.0);
}
