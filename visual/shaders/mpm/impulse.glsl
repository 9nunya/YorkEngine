// A collider's reaction impulse (fluid/mpm_solver.hxx): added in fixed
// point to its two ivec4 after the report header. The including kernel
// declares the report buffer.
void addImpulse(uint collider, vec3 linear, vec3 angular) {
    uint at = kHeaderWords + collider * 8u;
    for (uint k = 0u; k < 3u; ++k) {
        int l = toFixed(linear[k], kImpulseScale, kImpulseClamp);
        int a = toFixed(angular[k], kImpulseScale, kImpulseClamp);
        if (l != 0)
            atomicAdd(report[at + k], uint(l));
        if (a != 0)
            atomicAdd(report[at + 4u + k], uint(a));
    }
}
