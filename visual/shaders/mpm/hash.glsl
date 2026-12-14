// The grid's block hash (fluid/mpm_solver.hxx): open addressing over
// `hashKeys` (kEmpty when free) with linear probing, each probe loop bounded.
// A block's 64 nodes (4x4x4) are stored by its hash slot, at
// grid[slot * 64 ...], so a block is usable the moment its key is in the
// table: P2G inserts the blocks it scatters to as it goes, with no separate
// insertion or id pass. The table is cleared once per frame and only grows
// during it; each newly inserted slot is also appended to `blockSlots`, the
// list the grid update runs over (its indirect dispatch grows with it).
//
// A lookup never misses a block inserted by an earlier dispatch, even while
// others insert concurrently: slots only ever go from empty to a key, so the
// probe chain to an existing key never crosses an empty slot. Particles are
// kept 2 cells inside the grid's 4096 cells per axis (gather.comp, g2p.comp),
// so every stencil block coordinate is in 0..1023 and its key is valid
// (never kEmpty, never aliased).
//
// The including kernel declares hashKeys and the Params block P; a kernel
// that inserts defines MPM_HASH_INSERT and also declares report and
// blockSlots.
const uint kProbes = 64u;

// The quadratic stencil of a particle at `x`: its first node and the
// particle's offset from it, in cells.
void particleStencil(vec3 x, out ivec3 base, out vec3 fx) {
    vec3 local = (x - P.h.origin.xyz) / P.h.origin.w;
    base = ivec3(floor(local - 0.5));
    fx = local - vec3(base);
}

// The slot of the block with `key`, or kEmpty when it is not in the table.
uint findBlock(uint key) {
    uint mask = P.h.counts.z;
    uint slot = hashSlot(key, mask);
    for (uint probe = 0u; probe < kProbes; ++probe) {
        uint k = hashKeys[slot];
        if (k == key)
            return slot;
        if (k == kEmpty)
            return kEmpty;
        slot = (slot + 1u) & mask;
    }
    return kEmpty;
}

// The 2x2x2 blocks a particle's stencil may touch, by (x, y, z) bit of the
// index: block lo + bit along each axis. Missing ones (the stencil stays in
// one block along that axis, or the block is not in the table) are kEmpty.
void stencilBlocks(ivec3 base, out uint ids[8]) {
    ivec3 lo = base >> 2;
    ivec3 hi = (base + 2) >> 2;
    for (uint k = 0u; k < 8u; ++k) {
        ivec3 bit = ivec3(int(k & 1u), int((k >> 1) & 1u), int((k >> 2) & 1u));
        ivec3 b = lo + bit;
        ids[k] = any(greaterThan(b, hi)) ? kEmpty : findBlock(blockKey(b));
    }
}

// The grid node of stencil node `cell` (absolute cell coordinate) given the
// blocks from stencilBlocks, or kEmpty.
uint stencilNode(ivec3 base, ivec3 cell, uint ids[8]) {
    ivec3 bit = (cell >> 2) - (base >> 2);
    uint id = ids[bit.x | (bit.y << 1) | (bit.z << 2)];
    if (id == kEmpty)
        return kEmpty;
    ivec3 l = cell & 3;
    return id * 64u + uint(l.x + l.y * 4 + l.z * 16);
}

#ifdef MPM_HASH_INSERT
// The slot of the block with `key`, inserting it when it is new. The slot's
// first inserter appends it to blockSlots and grows the grid update's
// indirect dispatch (4 blocks per 256-thread group). Which thread wins, and
// so the list's order, varies between runs, but nothing computed depends on
// it: results stay bit-identical. A block the bounded probe cannot place is
// counted in kLostBlocks and gives kEmpty (its contributions are dropped).
uint claimBlock(uint key) {
    uint mask = P.h.counts.z;
    uint slot = hashSlot(key, mask);
    for (uint probe = 0u; probe < kProbes; ++probe) {
        // Neighbouring (sorted) particles claim the same blocks: a plain
        // read settles most of them without an atomic.
        uint seen = hashKeys[slot];
        if (seen == key)
            return slot;
        if (seen == kEmpty) {
            uint previous = atomicCompSwap(hashKeys[slot], kEmpty, key);
            if (previous == kEmpty) {
                uint listed = atomicAdd(report[kBlockCount], 1u);
                blockSlots[listed] = slot;
                atomicMax(report[kGridGroups], listed / 4u + 1u);
                return slot;
            }
            if (previous == key)
                return slot;
        }
        slot = (slot + 1u) & mask;
    }
    atomicAdd(report[kLostBlocks], 1u);
    return kEmpty;
}

// stencilBlocks, inserting the blocks that are new.
void claimStencilBlocks(ivec3 base, out uint ids[8]) {
    ivec3 lo = base >> 2;
    ivec3 hi = (base + 2) >> 2;
    for (uint k = 0u; k < 8u; ++k) {
        ivec3 bit = ivec3(int(k & 1u), int((k >> 1) & 1u), int((k >> 2) & 1u));
        ivec3 b = lo + bit;
        ids[k] = any(greaterThan(b, hi)) ? kEmpty : claimBlock(blockKey(b));
    }
}
#endif
