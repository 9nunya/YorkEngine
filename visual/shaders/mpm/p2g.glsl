// Particle to grid (fluid/mpm_solver.hxx), MLS-MPM with APIC (Hu et al.
// 2018): each particle scatters mass and momentum, including its stress as
// an affine term, over its 3x3x3 quadratic B-spline stencil with fixed-point
// int32 atomics. Integer sums do not depend on the order threads add them,
// so a step is bit-reproducible. Used by p2g.comp (a frame's first substep)
// and by g2p.comp, which scatters each particle's new state for the next
// substep right after gathering it (G2P2G: one particle pass per substep).
//
// Cauchy stress per particle:
//   -p I                Tait equation of state, gamma 7, p >= -tensile strength
//                       (a liquid's tension only where it is resolved)
//   2 mu_eff D_v        Herschel-Bulkley viscosity, clamped to the explicit
//                       limit rho h^2 / (6 dt) * safety. D_v is dev(sym(C))
//                       except where unresolved Newtonian jets lose tension.
//   2 G E               elastic deviatoric strain (yield-limited in g2p)
//   CSS surface stress  sigma (|g| I - g g^T / |g|), g the colour gradient
//                       g2p measured (Lafaurie et al. 1994)
//
// The including kernel declares the scatter target `grid` (int), hashKeys,
// report, blockSlots, the Params block P and the substep push constants p,
// and includes hash.glsl with MPM_HASH_INSERT. scatter() holds workgroup
// barriers: every invocation must call it (pass live = false when idle).

// Particles sample only the liquid side of the colour ramp: the outermost
// sit a quarter cell inside the surface, where c is already ~2/3, and the
// B-spline spreads the 0..1 ramp mostly outside the liquid. The CSS stress
// they carry integrates to about a third of sigma; this restores it
// (calibrated on two 1 cm drops merging, mpm_test).
const float kSurfaceBand = 3.0;

// Workgroup accumulation (sorted particles share a small neighbourhood):
// the group's stencil bounding box, up to kTile nodes, summed with shared
// atomics and flushed with one global atomic per node and channel. Integer
// sums are exact, so this gives the same grid as adding straight to it.
const uint kTile = 1024u;
shared int sTile[4u * kTile];
shared int sBox[6];

// One particle's contribution. xm: position, mass. vj: velocity, J. C: the
// APIC affine velocity (columns). e0, e1: the elastic strain as stored
// (xx, yy, zz, xy), (xz, yz). g: the colour gradient (xyz) and colour (w).
void scatter(bool live, vec4 xm, vec4 vj, mat3 C, uint material, vec4 e0, vec4 e1, vec4 g) {
    uint t = gl_LocalInvocationID.x;
    float h = P.h.origin.w;
    ivec3 base = ivec3(0);
    vec3 fx = vec3(0.0);
    vec3 w[3];
    vec3 v = vec3(0.0);
    float mass = 0.0;
    mat3 stressAffine = mat3(0.0);
    float invRef = 1.0 / P.h.scales.y;
    if (live) {
        Material mat = P.materials[material];
        float J = vj.w;
        mass = xm.w;
        v = vj.xyz;
        float volume0 = P.h.scales.x;

        // Pressure: Tait, gamma 7, B = K / 7 so K is the bulk modulus at rest.
        float pressure = mat.b.x / 7.0 * (pow(J, -7.0) - 1.0);
        // A liquid's cohesion (negative pressure, at most the tensile
        // strength) only where it is resolved: the colour field g.w g2p
        // measured is ~1 inside the liquid, ~2/3 at its surface and far less
        // round a lone drop or a one-particle thread, where tension pulling
        // on a few particles is the tensile instability (clumping that throws
        // them apart; honey's 200 Pa did). A gel keeps its full strength.
        bool ruptured = mat.elastic.x > 1.0 && e1.z != 0.0;
        float cohesion = mat.b.w > 0.0 && !ruptured ? 1.0 : smoothstep(0.55, 0.95, g.w);
        pressure = max(pressure, -mat.b.y * cohesion);

        mat3 D = 0.5 * (C + transpose(C));
        float trace = D[0][0] + D[1][1] + D[2][2];
        mat3 Ddev = D - (trace / 3.0) * mat3(1.0);
        float shearRate = sqrt(2.0 * (dot(Ddev[0], Ddev[0]) + dot(Ddev[1], Ddev[1]) + dot(Ddev[2], Ddev[2])));
        float rate = max(shearRate, 1.0e-3);
        float mu = mat.a.y * pow(rate, mat.a.z - 1.0);
        // A yield stress without elasticity: regularised Bingham viscosity.
        if (mat.b.w <= 0.0 && mat.a.w > 0.0)
            mu += mat.a.w / rate;
        float density = mat.a.x / J;
        mu = min(mu, P.h.tuning.x * density * h * h / (6.0 * p.dt));

        // In a sub-cell Newtonian jet the cohesion clamp removes the
        // tensile pressure that would balance the lateral stress from dev(D)
        // during axial extension. Recover the full rate tensor as that
        // pressure support disappears. Keep the bulk and solid laws intact
        // and leave the shear-rate viscosity calculation unchanged.
        float unresolved = (mat.b.w <= 0.0 && mat.a.w <= 0.0 && mat.a.z == 1.0)
            ? (1.0 - cohesion) : 0.0;
        mat3 viscousRate = Ddev + (unresolved * trace / 3.0) * mat3(1.0);
        mat3 sigma = -pressure * mat3(1.0) + 2.0 * mu * viscousRate;
        if (mat.b.w > 0.0 && !ruptured) {
            mat3 E = mat3(e0.x, e0.w, e1.x,
                          e0.w, e0.y, e1.y,
                          e1.x, e1.y, e0.z);
            if (mat.elastic.x > 1.0) {
                float traceE = E[0][0] + E[1][1] + E[2][2];
                sigma += (mat.b.w / J) * (E - (traceE / 3.0) * mat3(1.0));
            } else {
                sigma += 2.0 * mat.b.w * E;
            }
        }
        float gl = length(g.xyz);
        if (mat.b.z > 0.0 && gl > 1.0e-6)
            sigma += kSurfaceBand * mat.b.z * (gl * mat3(1.0) - outerProduct(g.xyz, g.xyz) / gl);

        // MLS-MPM: momentum_i += w (m v + (m C - dt V0 4/h^2 J sigma) (x_i - x_p)).
        stressAffine = mass * C - (p.dt * volume0 * 4.0 / (h * h) * J) * sigma;
        particleStencil(xm.xyz, base, fx);
        bsplineWeights(fx, w);
    }

    if (t == 0u) {
        sBox[0] = 0x7FFFFFFF; sBox[1] = 0x7FFFFFFF; sBox[2] = 0x7FFFFFFF;
        sBox[3] = -0x7FFFFFFF; sBox[4] = -0x7FFFFFFF; sBox[5] = -0x7FFFFFFF;
    }
    barrier();
    if (live) {
        for (int k = 0; k < 3; ++k) {
            atomicMin(sBox[k], base[k]);
            atomicMax(sBox[3 + k], base[k] + 2);
        }
    }
    barrier();
    ivec3 lo = ivec3(sBox[0], sBox[1], sBox[2]);
    ivec3 size = ivec3(sBox[3], sBox[4], sBox[5]) - lo + 1;
    // An empty group (no live particle) leaves the box inverted.
    bool tiled = sBox[0] <= sBox[3] && size.x <= int(kTile) && size.y <= int(kTile) && size.z <= int(kTile) &&
                 uint(size.x * size.y * size.z) <= kTile;
    uint volume = tiled ? uint(size.x * size.y * size.z) : 0u;
    for (uint k = t; k < 4u * volume; k += 256u)
        sTile[k] = 0;
    barrier();

    uint ids[8];
    if (live && !tiled)
        claimStencilBlocks(base, ids);
    if (live) {
        // Neighbouring threads start at different stencil nodes, so one
        // instruction's atomics rarely land on the same address.
        for (uint n = 0u; n < 27u; ++n) {
            uint k = (n + t) % 27u;
            int x = int(k % 3u), y = int((k / 3u) % 3u), z = int(k / 9u);
            float weight = w[x].x * w[y].y * w[z].z;
            vec3 dpos = (vec3(x, y, z) - fx) * h;
            vec3 momentum = weight * (mass * v + stressAffine * dpos) * invRef;
            ivec4 add = ivec4(toFixed(momentum.x, kMomentumScale, kMomentumClamp),
                              toFixed(momentum.y, kMomentumScale, kMomentumClamp),
                              toFixed(momentum.z, kMomentumScale, kMomentumClamp),
                              int(round(weight * mass * invRef * kMassScale)));
            ivec3 cell = base + ivec3(x, y, z);
            if (tiled) {
                ivec3 r = cell - lo;
                uint at = 4u * uint(r.x + size.x * (r.y + size.y * r.z));
                atomicAdd(sTile[at], add.x);
                atomicAdd(sTile[at + 1u], add.y);
                atomicAdd(sTile[at + 2u], add.z);
                atomicAdd(sTile[at + 3u], add.w);
            } else {
                uint node = stencilNode(base, cell, ids);
                if (node == kEmpty)
                    continue;
                uint at = node * 4u;
                atomicAdd(grid[at], add.x);
                atomicAdd(grid[at + 1u], add.y);
                atomicAdd(grid[at + 2u], add.z);
                atomicAdd(grid[at + 3u], add.w);
            }
        }
    }
    barrier();
    // Flush: one thread per node of the box.
    for (uint k = t; k < volume; k += 256u) {
        ivec4 sum = ivec4(sTile[4u * k], sTile[4u * k + 1u], sTile[4u * k + 2u], sTile[4u * k + 3u]);
        if (sum == ivec4(0))
            continue;
        ivec3 cell = lo + ivec3(int(k) % size.x, (int(k) / size.x) % size.y, int(k) / (size.x * size.y));
        uint id = claimBlock(blockKey(cell >> 2));
        if (id == kEmpty)
            continue;
        ivec3 l = cell & 3;
        uint at = (id * 64u + uint(l.x + l.y * 4 + l.z * 16)) * 4u;
        if (sum.x != 0) atomicAdd(grid[at], sum.x);
        if (sum.y != 0) atomicAdd(grid[at + 1u], sum.y);
        if (sum.z != 0) atomicAdd(grid[at + 2u], sum.z);
        if (sum.w != 0) atomicAdd(grid[at + 3u], sum.w);
    }
}
