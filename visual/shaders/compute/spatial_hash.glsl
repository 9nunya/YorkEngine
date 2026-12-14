// Uniform-grid spatial hash shared by every particle kernel (compute/
// spatial_hash.hxx). A point's cell is floor(p / cellSize); a cell's bucket
// is a hash of it masked to the bucket count (a power of two). The CPU side
// (SpatialHash::bucketOf) computes the same numbers.
//
// After SpatialHash::record, the points sorted by bucket are
// sortedIndex[cellStart[b] .. cellEnd[b]), cellStart = 0xFFFFFFFF when empty.
// A bucket can hold points of other cells that hashed to it: compare cells.

ivec3 hashCell(vec3 position, float cellSize) {
    return ivec3(floor(position / cellSize));
}

uint hashBucket(ivec3 cell, uint bucketMask) {
    uint h = (uint(cell.x) * 73856093u) ^ (uint(cell.y) * 19349663u) ^ (uint(cell.z) * 83492791u);
    return h & bucketMask;
}
