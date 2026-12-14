// Surface layer footprints (after helpers.glsl): where in a coarse cell
// (levels 1 and 2) its liquid and its residue lie, at up to 16 x 16 sub-cells
// (the finest level's cells with the default 2/8/32 cm levels). A coarse
// cell's volume is one number; without its footprint a pool folded into
// coarse cells when the camera walks away comes back as their squares, and
// is drawn as them. With it, a split (remap.comp) puts the liquid back where
// it was and the renderer draws a coarse pool with the same outline as a fine
// one.
//
// Stored after the cells in the cells buffer: coarse cell k (its index minus
// level 1's first) owns four uvec4 at counts.x + 4 k, the liquid's 256 bits
// (eight words) then the residue's. Sub-cell (sx, sy) of r per side is bit
// sy * r + sx.

const uint kMaskWords = 8u;

uint detailBase(uint index) {
    return P.h.counts.x + (index - P.h.levels[1].dims.y) * 4u;
}

// Sub-cells per side of a level's cell (the finest level's cells it covers,
// at most 16).
uint subPerSide(uint level) {
    return min(uint(round(P.h.levels[level].place.z / P.h.levels[0].place.z)), 16u);
}

// The sub-cell bit of world point `xz` in cell c of a coarse level.
uint subBit(uint level, ivec2 c, vec2 xz) {
    uint r = subPerSide(level);
    vec2 corner = P.h.levels[level].place.xy + vec2(c) * P.h.levels[level].place.z;
    ivec2 s = clamp(ivec2(floor((xz - corner) * P.h.levels[level].place.w * float(r))), ivec2(0), ivec2(int(r) - 1));
    return uint(s.y) * r + uint(s.x);
}

uint maskPop(uint mask[8]) {
    uint n = 0u;
    for (uint w = 0u; w < kMaskWords; ++w)
        n += uint(bitCount(mask[w]));
    return n;
}

bool maskHas(uint mask[8], uint bit) {
    return ((mask[bit >> 5] >> (bit & 31u)) & 1u) != 0u;
}

uint wordOf(uvec4 v, uint k) {
    return k == 0u ? v.x : (k == 1u ? v.y : (k == 2u ? v.z : v.w));
}
