// A collider's reaction impulse (fluid/mpm_solver.hxx): two ivec4 in the
// report. The otherwise unused fourth linear word flags an invalid sum.
bool accumulateImpulse(uint index, int value) {
    if (value == 0) return false;
    uint v = uint(value);
    uint previous = atomicAdd(report[index], v);
    uint sum = previous + v;
    return ((previous ^ sum) & (v ^ sum) & 0x80000000u) != 0u;
}

void addImpulse(uint collider, vec3 linear, vec3 angular) {
    uint at = kHeaderWords + collider * 8u;
    if (any(isnan(linear)) || any(isinf(linear)) || any(isnan(angular)) || any(isinf(angular)) ||
        any(greaterThan(abs(linear), vec3(kImpulseClamp))) ||
        any(greaterThan(abs(angular), vec3(kImpulseClamp)))) {
        atomicOr(report[at + 3u], 1u);
        return;
    }
    bool overflow = false;
    for (uint k = 0u; k < 3u; ++k) {
        int l = toFixed(linear[k], kImpulseScale, kImpulseClamp);
        int a = toFixed(angular[k], kImpulseScale, kImpulseClamp);
        bool linearOverflow = accumulateImpulse(at + k, l);
        bool angularOverflow = accumulateImpulse(at + 4u + k, a);
        overflow = overflow || linearOverflow || angularOverflow;
    }
    if (overflow) atomicOr(report[at + 3u], 1u);
}
