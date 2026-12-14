// The spray tier of the MPM solver (fluid/mpm_solver.hxx SprayDrop): drops
// 0.3-3 mm across, finer than the bulk's grid resolves, each its own
// ballistic body. A drop is two uvec4 (all integer, so no float store can
// flush a small volume count to zero as a denormal):
//   position  xyz world position (m, float bits), w its volume in whole
//             units of kSprayUnit m^3 (0 = dead), so merges, break-ups and
//             deposits move volume exactly
//   velocity  xyz (m/s, float bits), w meta: material in bits 0-3, group
//             (drops that never merge with each other) in bits 8-31
// Per frame, after the bulk's substeps (mpm_solver.cxx recordSpray):
//   spray_keys    alive test, sort key (material, hashed cell)
//   radix sort    compaction, and drops of a cell together
//   spray_gather  sorted copy (B), each (material, cell) key's range, draws
//   spray_pair    each drop's earliest collision partner this frame
//   spray_step    mutual pairs merge; then flight with air drag, a
//                 sphere-traced sweep against the solids, absorption into
//                 the bulk and deposits; written back to A and drawn
// The live drops sit in A at [0, kSprayCount); this frame's uploads are
// read from their own buffer as indices [kSprayCount, + uploaded), and the
// drops bulk particles broke up into (g2p.comp) were appended to A after
// those, at [kSprayCount + uploaded, + kSprayAppended).

const float kSprayUnit = 1.0e-15;     // m^3 per volume unit (MpmSolver::kSprayVolumeUnit)
const uint kSprayCellBits = 12u;      // hashed cells per material in the sort key
const uint kSprayDead = 0xFFFFu;      // the sort key of a dead drop (16-bit keys)
const uint kMaterialMask = 15u;

float sprayVolume(uint units) {
    return float(units) * kSprayUnit;
}

float sprayRadius(uint units) {
    return pow(3.0 * sprayVolume(units) / (4.0 * 3.14159265), 1.0 / 3.0);
}

ivec3 sprayCell(vec3 x, float cell) {
    return ivec3(floor(x / cell));
}

uint sprayBucket(ivec3 cell) {
    uint h = uint(cell.x) * 73856093u ^ uint(cell.y) * 19349663u ^ uint(cell.z) * 83492791u;
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    h ^= h >> 15;
    return h & ((1u << kSprayCellBits) - 1u);
}

uint sprayKey(uint material, ivec3 cell) {
    return (material << kSprayCellBits) | sprayBucket(cell);
}

struct Drop {
    vec3 x;
    uint units;
    vec3 v;
    uint meta;
};

Drop unpackDrop(uvec4 position, uvec4 velocity) {
    return Drop(uintBitsToFloat(position.xyz), position.w, uintBitsToFloat(velocity.xyz), velocity.w);
}

uvec4 packPosition(vec3 x, uint units) {
    return uvec4(floatBitsToUint(x), units);
}

uvec4 packVelocity(vec3 v, uint meta) {
    return uvec4(floatBitsToUint(v), meta);
}
