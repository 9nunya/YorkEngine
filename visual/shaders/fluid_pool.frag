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
// looks the same whichever level holds it. Each wet sub-cell is a round
// spot as wide as its liquid standing at the pool depth would cover (at most
// the sub-cell), smooth (Gaussian) at the edge; the spots of neighbouring
// wet cells add up and run together, and the outline is where their sum
// passes one half: a smooth curve through the cells, not their squares, and
// a lone drop a round spot. A cell counts only if its bed is the surface the
// pixel shows (not the floor under a table's edge, nor a pedestal's side)
// and the surface faces up. The edge is roughened a little so it does not
// read as a contour line.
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
const float kLn2 = 0.6931472;

struct Sample {
    float liquid;  // spot-weighted depth (m)
    float residue; // spot-weighted residue (m)
    float damp;    // 0..1, weighted
    float weight;  // of the cells on this surface
    float wet;     // the liquid's spots summed (the outline at one half)
    float dry;     // the residue's
    float wetSum;  // weights of the liquid's spots (to average its depth)
    float drySum;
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

// A spot's weight at distance d from its centre (one half at its radius).
float spot(float d, float radius) {
    return radius > 0.0 ? exp(-kLn2 * d * d / (radius * radius)) : 0.0;
}

// The finest-spaced sub-cell centred at `centre`: its liquid and residue
// (m^3) from whichever level holds it, added as spots round the pixel.
void addSub(vec2 centre, vec3 world, inout Sample s) {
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
    float d = distance(world.xz, centre);
    float area = fine * fine;
    float poolDepth = max(pool.shape.x, 1.0e-4);
    // A full cell's spot (radius half the spacing) fills the cell; less
    // liquid than a pool depth over it stands as a smaller spot.
    float whole = spot(d, 0.5 * fine);
    s.weight += whole;
    if (liquid > 0.0) {
        float radius = 0.5 * fine * sqrt(clamp(liquid / (poolDepth * area), 0.12, 1.0));
        float w = spot(d, radius);
        s.wet += w;
        s.wetSum += w;
        s.liquid += w * liquid / area;
    }
    if (residue > 0.0) {
        float radius = 0.5 * fine * sqrt(clamp(residue / (0.1 * poolDepth * area), 0.12, 1.0));
        float w = spot(d, radius);
        s.dry += w;
        s.drySum += w;
        s.residue += w * residue / area;
    }
    if (marked && (material == id || residueMaterial == id || (material == 0u && pool.params.w > 0.5)))
        s.damp += whole * float((cell.w >> 16) & 255u) / 255.0;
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
    // The 3 x 3 finest-spaced cells nearest the pixel (a spot reaches about
    // one and a half cells).
    vec2 grid = (world.xz - pool.level[0].xy) / fine - 0.5;
    vec2 nearest = round(grid);
    Sample s = Sample(0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    if (inside)
        for (int k = 0; k < 9; ++k) {
            vec2 g = nearest + vec2(float(k % 3 - 1), float(k / 3 - 1));
            addSub(pool.level[0].xy + (g + 0.5) * fine, world, s);
        }
    float norm = max(s.weight, 1.0e-6);
    s.damp /= norm;

    // The outline: where the wet cells' spots sum to one half, moved in and
    // out a little by noise.
    float film = max(pool.params.z, 1.0e-5);
    float rough = 0.16 * (stainNoise(world.xz * 55.0) - 0.5);
    float liquidEdge = s.wet - 0.5 + rough;
    float residueEdge = s.dry - 0.5 + rough;
    float pixelL = max(fwidth(s.wet), 1.0e-4);
    float pixelR = max(fwidth(s.dry), 1.0e-4);
    float coverLiquid = clamp(liquidEdge / pixelL + 0.5, 0.0, 1.0);
    float coverResidue = clamp(residueEdge / pixelR + 0.5, 0.0, 1.0);
    float damp = clamp(s.damp, 0.0, 1.0);

    // The depth of the wet cells round the pixel (not faded by the dry ones
    // at the edge), with a meniscus: it rises over the outer half cell inside
    // the outline, so the composite's normal catches the light there.
    float deep = s.liquid / max(s.wetSum, 1.0e-6);
    float rim = mix(0.35, 1.0, smoothstep(0.5, 1.0, s.wet));
    float wet = coverLiquid * max(deep * rim, film * 0.5);
    float dried = coverResidue * s.residue / max(s.drySum, 1.0e-6);
    float thickness = max(wet, dried);
    // Dry where only residue lies (or a surface still drying, darkened).
    float dryness = wet > 0.0 ? 1.0 - smoothstep(0.0, film, wet) * (dried > 0.0 ? 1.0 : 0.0) : 1.0;
    if (wet > 0.0 && dried <= 0.0)
        dryness = 0.0;
    float cover = max(coverLiquid, coverResidue);
    if (cover <= 0.0 && damp > 0.0) {
        // Damp: no film left, the surface still darkened as it dries.
        thickness = 1.0e-6;
        dryness = 1.0 - damp;
        cover = damp;
    }
    if (!inside || s.weight <= 0.0 || cover <= 0.0) {
        outFilm = vec4(0.0);
        return;
    }
    outFilm = vec4(thickness, thickness * dryness, cover, 0.0);
}
