// YorkFluid MLS-MPM liquid solver (fluid/mpm_solver.hxx): data layouts,
// fixed-point scales and helpers every mpm kernel shares. The C++ mirrors
// of these structs live in mpm_solver.cxx; keep both in step.
//
// Fixed point (int32 atomics: no float or 64-bit atomics on Apple GPUs).
// Mass and momentum are counted in units of the reference particle mass
// m_ref = 1000 kg/m^3 * V0 (V0 the particle volume), so the scales hold at
// any cell size:
//   mass      2^18 per m_ref       (one contribution <= 0.42 * 4 m_ref)
//   momentum  2^16 per m_ref*m/s   (one contribution clamped to 256 m_ref*m/s)
//   impulse   2^20 per N*s         (one node's share clamped to 16 N*s)
// See mpm_solver.cxx for the overflow bounds these give.
const float kMassScale = 262144.0;
const float kMomentumScale = 65536.0;
const float kImpulseScale = 1048576.0;
const float kMomentumClamp = 256.0;
const float kImpulseClamp = 16.0;
const uint kEmpty = 0xFFFFFFFFu;
const uint kMaxMaterials = 15u;

// Report buffer (uint words): a header, then two ivec4 per collider (the
// linear and angular reaction impulse on it this frame), then the impacts.
// Every header word but kCount and kSprayCount is zeroed at a frame's start.
const uint kBlockCount = 0u;   // grid blocks inserted this frame (hash.glsl blockSlots)
const uint kCount = 1u;        // live particles
const uint kNextCount = 2u;    // live particles after this frame's compaction
const uint kMaxSpeed = 3u;     // float bits of the fastest particle (m/s)
const uint kImpactCount = 4u;  // impacts this frame, including any past capacity
const uint kLostBlocks = 5u;   // stencil blocks the hash could not place
const uint kOverflow = 6u;     // a node's fixed-point mass wrapped
const uint kSprayCount = 7u;   // live spray drops (spray.glsl)
const uint kMaterialCounts = 8u;
const uint kMaterialFirst = 24u;
const uint kGridGroups = 40u;  // grid.comp's indirect dispatch: x groups, then 1, 1
// The live particles' bounds after the frame's last substep (g2p.comp): six
// words, x y z of the minimum then of the maximum, each an order-preserving
// uint of the float (orderedBits). The minimum is stored inverted so both
// accumulate with atomicMax from the frame's zero fill; 0 means no particle.
const uint kBounds = 44u;
// The spray tier's words (spray.glsl): this frame's counters, then the live
// drops per material and each material's first drop in the sorted spray.
const uint kSprayNext = 50u;      // live drops after this frame's compaction
const uint kSprayAppended = 51u;  // drops bulk particles broke up into this frame (g2p.comp)
const uint kSprayMaxSpeed = 52u;  // float bits of the fastest drop (m/s)
const uint kBrokenUp = 53u;       // bulk particles that broke up into spray
const uint kSprayMerged = 54u;    // pairs of drops merged in the air
const uint kSprayAbsorbed = 55u;  // drops absorbed into the bulk
const uint kSprayDeposited = 56u; // drops deposited on a solid
const uint kSprayCounts = 64u;
const uint kSprayFirst = 80u;
const uint kHeaderWords = 96u;
const uint kImpactWords = 12u;
// Impact kinds (the record's last word; fluid::Impact::absorbed). Kind
// kImpactSprayAbsorbed never reaches the solver's user: the C++ side folds
// it into a bulk particle (MpmSolver::retire).
const uint kImpactStruck = 0u;
const uint kImpactFilm = 1u;
const uint kImpactSprayDeposit = 2u;
const uint kImpactSprayAbsorbed = 3u;
const uint kImpactSmear = 4u;
// Liquid that went under the surface of open water (water.glsl): it left the
// solver there. Its `particle` word holds its volume in whole spray units
// (kSprayVolumeUnit), for the WaterBody to take exactly.
const uint kImpactWater = 5u;

// Particle flags (attrib.y).
const uint kFlagContact = 1u; // touching a collider or wall: impacts only on arrival
// Bits 8-31: how much of its own volume the particle has left on surfaces as
// smears, in 1/kSmearScale of its rest volume (g2p.comp smear()).
const uint kSmearScale = 16777215u;

struct Header {
    vec4 origin;    // xyz grid origin (m), w cell size h (m)
    vec4 gravity;   // xyz (m/s^2), w frame dt (s)
    vec4 boxMin;    // xyz container min, w friction
    vec4 boxMax;    // xyz container max, w stickiness
    vec4 removeMin; // xyz, w 1 when the removal box is active
    vec4 removeMax; // xyz, w materials whose settled film is absorbed (uint bits)
    uvec4 counts;   // x colliders, y container wall mask, z hash table mask, w max blocks
    uvec4 sizes;    // x max impacts, y emitted this frame, z capacity, w max colliders
    vec4 scales;    // x particle volume V0 (m^3), y m_ref (kg), z impact speed (m/s), w max speed (m/s)
    vec4 tuning;    // x viscous CFL safety, y drawn radius (m), z contact band (m), w removed-material mask (uint bits)
    vec4 spray;     // x break-up material mask (uint bits), y spray hash cell (m), z break-up speed (m/s), w max break-ups (uint bits)
    uvec4 sprayCounts; // x spray drops uploaded this frame, y spray capacity, z drops per broken-up particle, w volume units per bulk particle
    // Open water (water.glsl): up to kMaxWaters bodies whose surface takes liquid.
    vec4 waterInfo;    // x body count (uint bits), y materials that sink into it (uint bits), z depth below the surface at which liquid joins it (m)
    vec4 waterRect[4]; // xmin, zmin, xmax, zmax (m)
    vec4 waterPlane[4];// the surface: x level at the rectangle's centre (m), y slope along x, z slope along z
};

struct Material {
    vec4 a; // x density (kg/m^3), y viscosity / consistency K (Pa*s^n), z flow index n, w yield stress (Pa)
    vec4 b; // x bulk modulus (Pa), y tensile strength (Pa), z surface tension (N/m), w shear modulus (Pa)
    vec4 elastic; // x principal stretch at rupture (0: legacy elastic law)
};

struct Collider {
    vec4 position; // xyz centre (m), w bounding radius (-1 for an infinite plane)
    vec4 rotation; // quaternion xyzw
    vec4 extents;  // xyz shape size (see ColliderShape), w friction
    vec4 velocity; // xyz linear (m/s), w stickiness
    vec4 angular;  // xyz angular (rad/s)
    uvec4 meta;    // x shape: 0 sphere, 1 box, 2 capsule, 3 plane, 4 hull (hull.glsl; z first plane, w count); y bit 0 a settled film on it may be absorbed, bit 1 liquid sliding on it leaves smears
};

// Quadratic B-spline weights over the 3 nodes from `base`, fx = x/h - base
// in [0.5, 1.5).
void bsplineWeights(vec3 fx, out vec3 w[3]) {
    w[0] = 0.5 * (1.5 - fx) * (1.5 - fx);
    w[1] = 0.75 - (fx - 1.0) * (fx - 1.0);
    w[2] = 0.5 * (fx - 0.5) * (fx - 0.5);
}

// d w / d fx (per cell; divide by h for per metre).
void bsplineSlopes(vec3 fx, out vec3 d[3]) {
    d[0] = fx - 1.5;
    d[1] = -2.0 * (fx - 1.0);
    d[2] = fx - 0.5;
}

// Grid block keys: 10 bits of block coordinate per axis.
uint blockKey(ivec3 b) {
    return uint(b.x) | (uint(b.y) << 10) | (uint(b.z) << 20);
}
ivec3 blockOfKey(uint key) {
    return ivec3(int(key & 1023u), int((key >> 10) & 1023u), int((key >> 20) & 1023u));
}
uint hashSlot(uint key, uint mask) {
    uint h = key;
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;
    h *= 0x846ca68bu;
    h ^= h >> 16;
    return h & mask;
}

// A float's bits as a uint that sorts like the float (negative values
// flipped whole, positive ones with the sign bit set).
uint orderedBits(float value) {
    uint bits = floatBitsToUint(value);
    return (bits & 0x80000000u) != 0u ? ~bits : (bits | 0x80000000u);
}

int toFixed(float value, float scale, float clampTo) {
    return int(round(clamp(value, -clampTo, clampTo) * scale));
}

vec3 quatRotate(vec4 q, vec3 v) {
    vec3 t = 2.0 * cross(q.xyz, v);
    return v + q.w * t + cross(q.xyz, t);
}

// Signed distance from `x` to the collider (negative inside) and the
// outward surface normal there.
bool colliderInRange(vec4 sphere, vec3 x, float padding) {
    if (sphere.w < 0.0)
        return true;
    vec3 delta = sphere.xyz - x;
    float reach = sphere.w + max(0.0, padding) + 1.0e-5;
    return dot(delta, delta) <= reach * reach;
}

float colliderDistance(Collider c, vec3 x, out vec3 normal) {
    vec4 inverse = vec4(-c.rotation.xyz, c.rotation.w);
    vec3 p = quatRotate(inverse, x - c.position.xyz);
    uint shape = c.meta.x;
    vec3 n = vec3(0.0, 1.0, 0.0);
    float d;
    if (shape == 0u) {
        float r = length(p);
        d = r - c.extents.x;
        if (r > 1.0e-9)
            n = p / r;
    } else if (shape == 1u) {
        vec3 q = abs(p) - c.extents.xyz;
        vec3 outside = max(q, vec3(0.0));
        float l = length(outside);
        if (l > 0.0) {
            d = l;
            n = sign(p) * outside / l;
        } else {
            d = max(q.x, max(q.y, q.z));
            if (q.x >= q.y && q.x >= q.z)
                n = vec3(p.x >= 0.0 ? 1.0 : -1.0, 0.0, 0.0);
            else if (q.y >= q.z)
                n = vec3(0.0, p.y >= 0.0 ? 1.0 : -1.0, 0.0);
            else
                n = vec3(0.0, 0.0, p.z >= 0.0 ? 1.0 : -1.0);
        }
    } else if (shape == 2u) {
        vec3 axis = vec3(0.0, clamp(p.y, -c.extents.y, c.extents.y), 0.0);
        vec3 off = p - axis;
        float r = length(off);
        d = r - c.extents.x;
        n = r > 1.0e-9 ? off / r : vec3(1.0, 0.0, 0.0);
    } else {
        d = p.y;
    }
    normal = quatRotate(c.rotation, n);
    return d;
}

vec3 colliderVelocityAt(Collider c, vec3 x) {
    return c.velocity.xyz + cross(c.angular.xyz, x - c.position.xyz);
}

// Distance from `x` to container wall `wall` (0 -X, 1 +X, 2 -Y, 3 +Y,
// 4 -Z, 5 +Z), negative outside the box, and the normal into the box.
float wallDistance(Header h, uint wall, vec3 x, out vec3 normal) {
    uint axis = wall >> 1;
    bool upper = (wall & 1u) != 0u;
    normal = vec3(0.0);
    normal[axis] = upper ? -1.0 : 1.0;
    return upper ? h.boxMax[axis] - x[axis] : x[axis] - h.boxMin[axis];
}

// A boundary's response to velocity `v` against a surface moving at `vc`
// with normal `n`: no approach, Coulomb friction while pressed against it,
// and `stick` (0..1) removing separation and sliding.
vec3 boundaryVelocity(vec3 v, vec3 vc, vec3 n, float friction, float stick) {
    vec3 rel = v - vc;
    float vn = dot(rel, n);
    if (vn >= 0.0 && stick <= 0.0)
        return v;
    vec3 vt = rel - vn * n;
    float vtLength = length(vt);
    if (vn < 0.0 && vtLength > 1.0e-9)
        vt *= max(0.0, 1.0 + friction * vn / vtLength);
    vt *= 1.0 - stick;
    float vnAfter = vn < 0.0 ? 0.0 : vn * (1.0 - stick);
    return vc + vt + vnAfter * n;
}
