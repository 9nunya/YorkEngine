// YorkFluid surface layer (fluid/surface_layer.hxx): layouts and helpers
// every surface kernel shares. The C++ mirrors live in surface_layer.cxx;
// keep both in step.
//
// Cells, all levels in turn (level l's cell (i, j) at first + j * size + i),
// one uvec4 each:
//   x  volume, whole kVolumeUnit (1e-12 m^3)
//   y  bed height (float bits) once known (kValid); before that, while a bed
//      is asked for (kNeeded), the height to look under (orderedBits, the
//      highest asked for wins)
//   z  residue, whole kVolumeUnit of dried solids
//   w  meta: bits 0-3 material id + 1 (0 none), 4-7 residue material id + 1,
//      kValid, kNeeded, kHole, kDeposited, kFlowing; 16-23 wetness (255 just
//      wet, decaying once dry), 24-31 the bed's porosity (0..255)

const uint kValid = 1u << 8;      // the bed is known
const uint kNeeded = 1u << 9;     // a bed is asked for (the bed kernel finds it)
const uint kHole = 1u << 10;      // nothing under it: liquid flowing there spills
const uint kDeposited = 1u << 11; // asked for by a deposit: with no ground found, the deposit's own height
const uint kFlowing = 1u << 12;   // its outflow was not zero last substep
const uint kMaterialMask = 15u;
const uint kNone = 0u;

const float kUnit = 1.0e-12;      // m^3 per volume unit
const float kProbe = 0.03;        // m above the liquid a bed is looked for under
const float kNoBed = -1.0e6;      // a hole's bed

// Spill words: bits 0-27 units spilled and not collected, 28-31 the
// directions this substep's outflow spilled to (their out units are not
// another cell's inflow).
const uint kSpillUnits = 0x0FFFFFFFu;

// Report words (uint): a header, then kSpillWords per spill record.
const uint kWetCells = 0u;
const uint kSpillCount = 1u;
const uint kLostLo = 2u;          // units deposited outside every level (and kLostLo + 1: high word)
const uint kBounds = 4u;          // 6 words: min (inverted ordered bits) xyz, max xyz
const uint kMaxDepth = 10u;       // float bits
const uint kDampCells = 11u;      // cells with no liquid left, still drying (wetness)
const uint kVolume = 16u;         // per material: lo, hi
const uint kEvaporated = 48u;
const uint kSoaked = 80u;
const uint kResidue = 112u;
const uint kReportHeader = 160u;
const uint kSpillWords = 8u;

struct Level {
    vec4 place;  // xy world x, z of cell (0, 0)'s corner; z cell size (m); w 1 / cell size
    uvec4 dims;  // x size (cells per side), y index of cell (0, 0), z cells of this level per coarser cell (0: none), w 0
    ivec4 hole;  // the finer level's square in this level's cells: xy min, zw max (exclusive); empty for level 0
};

struct SurfaceMaterial {
    vec4 a;      // x pool depth (m), y film depth (m), z kinematic viscosity (m^2/s), w evaporation (m/s)
    vec4 b;      // x solids 0..1, y staining 0..1
    vec4 stain;  // rgb wet colour (linear)
    vec4 dried;  // rgb residue colour (linear)
};

struct GroundShape {
    vec4 position; // xyz centre, w porosity 0..1
    vec4 rotation; // quaternion xyzw
    vec4 extents;  // xyz (as fluid::Collider), w shape: 0 sphere, 1 box, 2 capsule, 3 plane
};

struct Header {
    Level levels[3];
    vec4 step;            // x substep dt (s), y gravity (m/s^2), z frame dt (s), w 0
    uvec4 counts;         // x cells (all levels), y ground shapes, z CPU deposits, w the solver's impacts are read
    uvec4 masks;          // x cleared materials, y max spill records, z flags (1: find every known bed again), w seed
    uvec4 layerColliders; // bit c: collider c's films and spray deposits are the layer's
    vec4 terrain;         // x size (m), y resolution, z porosity, w 1 with a terrain
    uvec4 impact;         // x first impact word in the solver's report, y max impacts
};

// Every kernel declares its parameters (binding varies) as
//   layout(std430, ...) readonly buffer Params { Header h; SurfaceMaterial materials[16]; GroundShape ground[]; } P;
// and then includes surface/helpers.glsl (which reads P).

