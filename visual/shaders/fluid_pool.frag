#version 450

// One liquid's pools and films from the surface layer (fluid/surface_layer.hxx)
// laid on the opaque scene, into the liquid's film image like its wall runs
// (fluid_stain.frag), for the same composite (fluid_stain_composite.frag) to
// shade:
//   r  metres of liquid (or of dried residue)
//   g  metres times dryness
//   b  coverage, antialiased at the outline
// The opaque surface under the pixel (from the depth) is looked up in the
// layer, which is a height field of liquid on a bed. The liquid is rebuilt
// at the finest level's spacing wherever it is held: a coarse cell's volume
// lies on the sub-cells its footprint marks (surface/detail.glsl), so a pool
// looks the same whichever level holds it. Nothing is drawn per cell: how wet
// the ground is and how deep the liquid stands are both smooth fields, the
// cells round the pixel weighed by a cubic B-spline (4 x 4 of them), which
// has no trace of the grid in it: alternate wet and dry cells run together
// into one film instead of a chequer of spots. The outline is a level of the
// wetness, looked up a little off the pixel, by a wandering offset (noise a
// few centimetres and one centimetre across), so an edge follows neither the
// axes nor the cells. A cell holding next to nothing (a droplet's worth)
// fades out: droplets are drawn where they landed, by the marks of
// fluid_stain.frag. A cell counts only if its bed is the surface the pixel
// shows (not the floor under a table's edge, nor a pedestal's side) and the
// surface faces up.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outFilm;

#include "frame_uniforms.glsl"
#include "screen.glsl"
#include "fluid_stain.glsl"

layout(set = 1, binding = 0) uniform sampler2D sceneDepth;
layout(std430, set = 2, binding = 0) readonly buffer Cells { uvec4 cells[]; };

layout(push_constant) uniform Pool {
    vec4 level[3];  // x, y origin (world x, z of cell (0, 0)'s corner), z cell size (m), w cells per side
    uvec4 first;    // xyz index of each level's cell (0, 0); w the material (slot) drawn
    vec4 params;    // x 1 / width, y 1 / height, z film depth (m), w 1: also the damp cells no liquid owns
    vec4 shape;     // x pool depth (m)
} pool;

const uint kValid = 1u << 8;
const float kUnit = 1.0e-12;
// Where the outline runs in the wetness (a cell on its own peaks at 4/9).
const float kEdge = 0.2;

struct Sample {
    float weight;   // of the cells on this surface
    float wet;      // how wet, 0..1 (each cell's share, weighed)
    float liquid;   // depth (m), weighed
    float dry;      // the same of the residue
    float residue;
    float damp;     // 0..1, weighed
};

// The level whose square holds `xz` most finely; -1 outside every level.
int levelAt(vec2 xz) {
    for (int l = 0; l < 3; ++l) {
        vec2 c = (xz - pool.level[l].xy) / pool.level[l].z;
        if (all(greaterThanEqual(c, vec2(0.0))) && all(lessThan(c, vec2(pool.level[l].w))))
            return l;
    }
    return -1;
}

// The finest-spaced sub-cell centred at `centre`: its liquid and residue
// (m^3) from whichever level holds it, added with weight `w`.
void addSub(vec2 centre, vec3 world, float w, inout Sample s) {
    int l = levelAt(centre);
    if (l < 0)
        return;
    float size = pool.level[l].z;
    int n = int(pool.level[l].w);
    ivec2 c = clamp(ivec2(floor((centre - pool.level[l].xy) / size)), ivec2(0), ivec2(n - 1));
    uint index = pool.first[l] + uint(c.y * n + c.x);
    uvec4 cell = cells[index];
    if ((cell.w & kValid) == 0u)
        return;
    // Not the surface this pixel shows (a bed is found at a cell's centre:
    // on a slope the surface half a cell away lies higher or lower by up to
    // that much).
    if (abs(world.y - uintBitsToFloat(cell.y)) > 0.01 + 0.75 * size)
        return;
    float fine = pool.level[0].z;
    uint id = pool.first.w + 1u;
    uint material = cell.w & 15u;
    uint residueMaterial = (cell.w >> 4) & 15u;
    float liquid = material == id ? float(cell.x) * kUnit : 0.0;
    float residue = residueMaterial == id ? float(cell.z) * kUnit : 0.0;
    float share = (fine * fine) / (size * size);
    bool marked = true; // the sub-cell lies in a footprint (or its cell has none)
    if (l > 0) {
        // The coarse cell's footprints: its volume on the marked sub-cells.
        uint r = min(uint(round(size / fine)), 16u);
        ivec2 sc = clamp(ivec2(floor((centre - pool.level[l].xy - vec2(c) * size) / size * float(r))),
                         ivec2(0), ivec2(int(r) - 1));
        uint bit = uint(sc.y) * r + uint(sc.x);
        uint total = pool.first.z + uint(pool.level[2].w * pool.level[2].w);
        uint base = total + (index - pool.first.y) * 4u;
        float subShare = (fine * fine) * float(r * r) / (size * size);
        uint pops[2] = uint[2](0u, 0u);
        bool has[2] = bool[2](false, false);
        for (uint k = 0u; k < 2u; ++k) {
            uvec4 a = cells[base + 2u * k], b = cells[base + 2u * k + 1u];
            pops[k] = uint(bitCount(a.x) + bitCount(a.y) + bitCount(a.z) + bitCount(a.w) +
                           bitCount(b.x) + bitCount(b.y) + bitCount(b.z) + bitCount(b.w));
            uvec4 v = (bit >> 7) == 0u ? a : b;
            uint word = (bit >> 5) & 3u;
            uint w = word == 0u ? v.x : (word == 1u ? v.y : (word == 2u ? v.z : v.w));
            has[k] = ((w >> (bit & 31u)) & 1u) != 0u;
        }
        liquid = pops[0] == 0u ? liquid * share : (has[0] ? liquid * subShare / float(pops[0]) : 0.0);
        residue = pops[1] == 0u ? residue * share : (has[1] ? residue * subShare / float(pops[1]) : 0.0);
        marked = (pops[0] == 0u && pops[1] == 0u) || has[0] || has[1];
    }
    float area = fine * fine;
    float film = max(pool.params.z, 1.0e-5);
    float depth = liquid / area;
    float crust = residue / area;
    s.weight += w;
    s.wet += w * smoothstep(0.35 * film, 1.2 * film, depth);
    s.liquid += w * depth;
    s.dry += w * smoothstep(0.03 * film, 0.15 * film, crust);
    s.residue += w * crust;
    if (marked && (material == id || residueMaterial == id || (material == 0u && pool.params.w > 0.5)))
        s.damp += w * float((cell.w >> 16) & 255u) / 255.0;
}

// How far off the pixel the cells are looked up (m): the outline's wander.
vec2 wander(vec2 at) {
    vec2 broad = vec2(stainNoise(at * 21.0), stainNoise(at * 21.0 + 31.7)) - 0.5;
    vec2 mid = vec2(stainNoise(at * 58.0 + 5.3), stainNoise(at * 58.0 + 77.1)) - 0.5;
    vec2 fine = vec2(stainNoise(at * 170.0 + 9.1), stainNoise(at * 170.0 + 43.9)) - 0.5;
    return broad * 0.024 + mid * 0.010 + fine * 0.0022;
}

// The four cubic B-spline weights of a point `f` (0..1) past the second cell.
vec4 bspline(float f) {
    float g = 1.0 - f;
    return vec4(g * g * g, 4.0 - 3.0 * f * f * (2.0 - f), 4.0 - 3.0 * g * g * (2.0 - g), f * f * f) / 6.0;
}

void main() {
    // The pixel's own depth, as the wall runs read it (fluid_stain.frag).
    vec2 uv = gl_FragCoord.xy * pool.params.xy;
    float depth = texelFetch(sceneDepth, ivec2(gl_FragCoord.xy), 0).r;
    vec3 world = worldFromDepth(uv, depth);
    vec3 facing = cross(dFdx(world), dFdy(world));
    bool up = depth < 1.0 && dot(facing, facing) > 1.0e-20 && abs(normalize(facing).y) >= 0.55;
    // Nothing returns before the derivatives below: they need the whole quad.
    bool inside = up && levelAt(world.xz) >= 0;
    float fine = pool.level[0].z;
    vec2 grid = (world.xz + wander(world.xz) - pool.level[0].xy) / fine - 0.5;
    vec2 corner = floor(grid);
    vec4 wx = bspline(grid.x - corner.x);
    vec4 wy = bspline(grid.y - corner.y);
    Sample s = Sample(0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    if (inside)
        for (int k = 0; k < 16; ++k) {
            ivec2 o = ivec2(k & 3, k >> 2);
            addSub(pool.level[0].xy + (corner + vec2(o) - 0.5) * fine, world, wx[o.x] * wy[o.y], s);
        }
    // Cells off this surface (a wall's foot, a table's edge) do not thin it.
    float norm = max(s.weight, 0.25);
    s.wet /= norm;
    s.liquid /= norm;
    s.dry /= norm;
    s.residue /= norm;
    s.damp /= norm;

    float film = max(pool.params.z, 1.0e-5);
    float pixelL = max(fwidth(s.wet), 1.0e-4);
    float pixelR = max(fwidth(s.dry), 1.0e-4);
    float coverLiquid = clamp((s.wet - kEdge) / pixelL + 0.5, 0.0, 1.0);
    float coverResidue = clamp((s.dry - kEdge) / pixelR + 0.5, 0.0, 1.0);
    float damp = clamp(s.damp, 0.0, 1.0);

    // The depth of the wet ground round the pixel (not thinned by the dry
    // cells past the edge), rounding up from the outline: the meniscus the
    // composite's normal catches the light on.
    float deep = s.liquid / max(s.wet, kEdge);
    float rim = smoothstep(0.0, 1.0, (s.wet - kEdge) / 0.42);
    float wet = coverLiquid * max(deep * mix(0.3, 1.0, rim), film * 0.5);
    float dried = coverResidue * s.residue / max(s.dry, kEdge);
    float thickness = max(wet, dried);
    // Dry where only residue lies (or a surface still drying, darkened).
    float dryness = wet > 0.0 ? 1.0 - smoothstep(0.0, film, wet) * (dried > 0.0 ? 1.0 : 0.0) : 1.0;
    if (wet > 0.0 && dried <= 0.0)
        dryness = 0.0;
    float cover = max(coverLiquid, coverResidue);
    float onlyDamp = 0.0;
    if ((cover <= 0.0 || thickness < 4.0e-6) && damp > 0.0) {
        // Damp: no film left (or none that is seen), the surface still darkened as it dries.
        thickness = 1.0e-6;
        dryness = 1.0 - damp;
        cover = damp;
        onlyDamp = damp;
    }
    if (!inside || s.weight <= 0.0 || cover <= 0.0) {
        outFilm = vec4(0.0);
        return;
    }
    // a: how much of the cover is damp ground, which has no film to be thin.
    outFilm = vec4(thickness, thickness * dryness, cover, onlyDamp);
}
