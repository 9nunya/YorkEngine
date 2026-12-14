// Surface layer helpers (after the kernel has declared its Params block P).

uint levelOf(uint index) {
    return index < P.h.levels[1].dims.y ? 0u : (index < P.h.levels[2].dims.y ? 1u : 2u);
}

ivec2 cellOf(uint level, uint index) {
    uint local = index - P.h.levels[level].dims.y;
    uint n = P.h.levels[level].dims.x;
    return ivec2(int(local % n), int(local / n));
}

uint indexOf(uint level, ivec2 c) {
    return P.h.levels[level].dims.y + uint(c.y) * P.h.levels[level].dims.x + uint(c.x);
}

bool inSquare(uint level, ivec2 c) {
    int n = int(P.h.levels[level].dims.x);
    return all(greaterThanEqual(c, ivec2(0))) && all(lessThan(c, ivec2(n)));
}

bool inHole(uint level, ivec2 c) {
    ivec4 hole = P.h.levels[level].hole;
    return all(greaterThanEqual(c, hole.xy)) && all(lessThan(c, hole.zw));
}

ivec2 cellAt(uint level, vec2 world) {
    return ivec2(floor((world - P.h.levels[level].place.xy) * P.h.levels[level].place.w));
}

vec2 centreOf(uint level, ivec2 c) {
    return P.h.levels[level].place.xy + (vec2(c) + 0.5) * P.h.levels[level].place.z;
}

// The level and cell owning a world point (the finest whose square holds
// it); false outside every level.
bool ownerOf(vec2 world, out uint level, out ivec2 c) {
    for (uint l = 0u; l < 3u; ++l) {
        c = cellAt(l, world);
        if (inSquare(l, c) && !inHole(l, c)) {
            level = l;
            return true;
        }
    }
    level = 0u;
    c = ivec2(0);
    return false;
}

float cellArea(uint level) {
    float s = P.h.levels[level].place.z;
    return s * s;
}

float depthOf(uint units, uint level) {
    return float(units) * kUnit / cellArea(level);
}

// A float's bits as a uint that sorts like the float.
uint orderedBits(float value) {
    uint bits = floatBitsToUint(value);
    return (bits & 0x80000000u) != 0u ? ~bits : (bits | 0x80000000u);
}

float orderedFloat(uint ordered) {
    return uintBitsToFloat((ordered & 0x80000000u) != 0u ? (ordered & 0x7FFFFFFFu) : ~ordered);
}

uint hash32(uint x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

// Uniform in [0, 1).
float random01(uint a, uint b) {
    return float(hash32(a ^ hash32(b)) >> 8) * (1.0 / 16777216.0);
}

// `amount` (units, may be fractional) rounded so its mean is exact.
uint stochasticUnits(float amount, uint a, uint b) {
    if (!(amount > 0.0))
        return 0u;
    float whole = floor(amount);
    return uint(min(whole, 4.0e9)) + (random01(a, b) < amount - whole ? 1u : 0u);
}

uint materialOf(uint meta) {
    return meta & kMaterialMask;
}

