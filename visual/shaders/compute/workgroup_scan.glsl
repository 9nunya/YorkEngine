// Workgroup-wide scans over 256 threads in shared memory (no subgroup
// operations, so they run on every Vulkan device). Every thread of the
// workgroup must call them: they contain barriers.

shared uint wgScan[256];

// Exclusive prefix sum of `value` over the workgroup's threads, in thread
// order; `total` is the sum of all of them.
uint workgroupExclusiveScan(uint value, out uint total) {
    uint id = gl_LocalInvocationID.x;
    wgScan[id] = value;
    barrier();
    // Hillis-Steele: 8 doubling steps for 256 threads.
    for (uint offset = 1u; offset < 256u; offset <<= 1u) {
        uint add = id >= offset ? wgScan[id - offset] : 0u;
        barrier();
        wgScan[id] += add;
        barrier();
    }
    total = wgScan[255];
    uint inclusive = wgScan[id];
    barrier();
    return inclusive - value;
}

uint workgroupReduce(uint value) {
    uint total;
    workgroupExclusiveScan(value, total);
    return total;
}
