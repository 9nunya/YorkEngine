#include "fluid/mpm_solver.hxx"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <numbers>
#include <stdexcept>

// Design notes (see also shaders/mpm/common.glsl).
//
// Frame: zero both grids over the previous frame's blocks and clear the
// block hash -> emit -> keys (alive test, sort key: material then block) ->
// stable radix sort -> gather into the other particle set -> P2G into grid
// A. That compacts removed and aged-out particles, groups the render buffer
// by material, and keeps neighbours together for the atomics.
//
// Substep (2 dispatches): the grid update (indirect, over the blocks
// inserted so far this frame), then G2P2G: each particle gathers from the
// grid, moves, and scatters its new state into the other grid for the next
// substep (Wang et al. 2020's G2P2G; the last substep writes the
// render buffer instead). Blocks are stored by hash slot and P2G inserts
// the blocks it scatters to as it goes, so the hash only grows within a
// frame, needs no halo, and never misses a block however far a particle
// moves. Which thread inserts a block varies, but nothing computed depends
// on it, so results stay bit-identical. The grid update converts its grid
// to velocities in place and zeroes the other, which the previous G2P read
// and the coming one scatters into. On Apple GPUs a pass costs mostly its
// dispatch and barrier rather than its arithmetic, hence few, fused passes.
// P2G sums each workgroup's stencils in a shared-memory tile first (sorted
// particles share a neighbourhood), then flushes one global atomic per node
// and channel.
//
// Substep count: dt <= cfl * h / (max speed + P-wave speed) with the max
// speed read back one frame late, plus the viscous and capillary limits.
// For the presets the acoustic limit is the one that binds: water's sound
// speed sqrt(K / rho) = 7.1 m/s is already only ~3x the flow speeds of a
// splash (a stiffer, 10x-flow-speed Tait EOS would need ~3x the substeps),
// while the viscous limit (water ~19 s, honey 2.7 ms at h = 1.5 cm) and the
// capillary one (~86 ms) sit far above it. Water at 1/60 s takes ~10.
//
// Fixed point (int32): with m_ref = 1000 kg/m^3 * V0 and density <= 4000,
// one particle adds at most 0.42 * 4 * 2^18 = 4.4e5 to a node's mass, so a
// node wraps only past ~4800 such contributions; a liquid at rest puts ~8
// particles' worth (16 at J = 0.5) on a node, 64 m_ref at the densest:
// 1.7e7, 1/125 of the range. Momentum contributions are clamped to
// 256 m_ref*m/s (2^24 units); a dense node at the 30 m/s speed cap holds
// 64 * 30 = 1920 m_ref*m/s = 1.3e8 units, 1/17 of the range. Reaction
// impulses: 2^20 per N*s, each node's share clamped to 16 N*s, +-2048 N*s per
// collider per frame. A wrapped (negative) node mass is treated as empty
// and flagged in the report instead of exploding. The reaction counts both
// the grid's boundary projection and g2p's particle-level push-out.
//
// Viscosity: explicit, as MLS stress 2 mu dev(sym C). Explicit diffusion is
// stable for dt <= rho h^2 / (6 mu); the substep chooser honours that limit
// (times viscousSafety) for Newtonian materials, and the GPU clamps each
// particle's effective viscosity to it for the actual substep, so a stiffer
// setting than the substep budget allows degrades to the most viscous stable
// liquid instead of blowing up. At h = 1.5 cm honey (10 Pa*s) needs dt <=
// 2.7 ms: real honey runs unclamped at the usual 1-1.5 ms substeps.
// Walls are no-slip through viscosity (wetting): within a cell of a surface
// a particle's sliding velocity decays at the wall-shear rate 2 mu / (rho
// d^2) across a sub-grid film d = 1.5 mm thick (g2p kWallLayer): water
// still runs, blood splats and stays near where it lands, honey sticks.
// Coulomb friction (Collider::friction) is extra, 0 by default.
//
// Under-resolved liquid (a drop, a one-particle stream): a liquid's J is
// never below its rest density over the grid's density at the particle
// (g2p), and its tensile strength only acts where the colour field says the
// liquid is resolved (p2g). Integrated alone, J of a lone particle stopped
// by a wall fell ~40% in one substep and the gamma-7 pressure threw it off
// at several times its landing speed; tension on a thin honey thread
// clumped it explosively (the tensile instability).
//
// Yield stress: Herschel-Bulkley as elasto-viscoplasticity (as Yue et al.
// 2015 for foams). A material with a shear modulus stores elastic deviatoric
// strain, returned to the von Mises surface |s| <= sqrt(2) tau_y each
// substep, plus a viscous K gamma_dot^n part: below yield it is an elastic
// solid (a gelatin cube holds its shape), above it flows with stress
// tau_y + K gamma_dot^n. Without a shear modulus the yield stress becomes a
// regularised Bingham viscosity tau_y / gamma_dot, clamped like any other.
//
// Surface tension: the continuum surface stress of Lafaurie et al. 1994,
// T = sigma (|g| I - g g^T / |g|) with g the gradient of the colour field
// c = grid mass / (rho h^3). g2p measures g at each particle from the grid
// (B-spline gradients), p2g adds T to the particle's stress next substep, so
// it costs no extra pass. Its divergence is sigma kappa grad c: drops round
// up and coalesce. Particles only sample the liquid side of the colour ramp,
// so the stress is scaled by 3 (p2g.comp kSurfaceBand, calibrated on two
// merging 1 cm drops) to give the physical sigma back. With a small tensile pressure (Material::tensileStrength)
// the liquid also holds together instead of misting into separate particles.
namespace york::fluid {
    namespace {
        constexpr uint32_t kHeaderWords = 96;
        constexpr uint32_t kImpactWords = 12;
        constexpr uint32_t kMaxSlots = 16; // material array length in the shaders
        constexpr float kImpulseScale = 1048576.0f;

        struct GpuHeader {
            glm::vec4 origin, gravity, boxMin, boxMax, removeMin, removeMax;
            glm::uvec4 counts, sizes;
            glm::vec4 scales, tuning;
            glm::vec4 spray;
            glm::uvec4 sprayCounts;
            glm::vec4 waterInfo;
            glm::vec4 waterRect[4];
            glm::vec4 waterPlane[4];
        };
        static_assert(sizeof(GpuHeader) == 336);
        // A spray drop as the kernels hold it (shaders/mpm/spray.glsl).
        struct GpuSprayDrop {
            glm::vec3 position;
            uint32_t units;
            glm::vec3 velocity;
            uint32_t meta;
        };
        static_assert(sizeof(GpuSprayDrop) == 32);
        struct GpuMaterial {
            glm::vec4 a, b, elastic;
        };
        static_assert(sizeof(GpuMaterial) == 48);
        struct GpuCollider {
            glm::vec4 position, rotation, extents, velocity, angular;
            glm::uvec4 meta;
        };
        static_assert(sizeof(GpuCollider) == 96);

        struct CountPush {
            uint32_t count;
        };
        constexpr uint32_t kGridGroupsWord = 40; // common.glsl kGridGroups
        // Report words of the spray tier (common.glsl).
        constexpr uint32_t kSprayCountWord = 7;
        constexpr uint32_t kSprayMaxSpeedWord = 52;
        constexpr uint32_t kBrokenUpWord = 53;
        constexpr uint32_t kSprayMergedWord = 54;
        constexpr uint32_t kSprayAbsorbedWord = 55;
        constexpr uint32_t kSprayDepositedWord = 56;
        constexpr uint32_t kSprayCountsWord = 64;
        // Impact kind of a drop absorbed into the bulk (common.glsl
        // kImpactSprayAbsorbed): its `particle` holds the volume units and
        // its `normal` the drop's velocity. Consumed by retire().
        constexpr uint32_t kSprayAbsorbedKind = 3;
        // The spray's sort key is 16 bits (spray.glsl); its range table has
        // a start and an end per key.
        constexpr uint32_t kSprayKeys = 65536;
        constexpr uint32_t kSprayKeyBits = 16;
        constexpr uint32_t kClearPass = 2;       // grid.comp's SubstepPush::last for the frame's clear
        // Bits of the compaction sort key (keys.comp): material, then 4 bits
        // of block coordinate per axis.
        constexpr uint32_t kSortBits = 16;

        struct SubstepPush {
            float dt;
            uint32_t substep;
            uint32_t last;
            uint32_t count;
        };

        compute::Buffer deviceBuffer(compute::Context &context, const vk::DeviceSize bytes) {
            return compute::Buffer{context.device(), bytes, compute::Memory::Device};
        }

        vk::DeviceSize paramsBytes(const uint32_t colliders) {
            // The colliders, then the hull planes five to an entry (hull.glsl).
            return sizeof(GpuHeader) + kMaxSlots * sizeof(GpuMaterial) +
                   (std::max(colliders, 1u) + MpmSolver::kMaxHullPlanes / 5u) * sizeof(GpuCollider);
        }

        // Compute and transfer work so far finished before a transfer writes
        // (fills of buffers kernels or copies still read).
        void beforeTransferWrite(const compute::Context &context, const vk::CommandBuffer commands) {
            using S = vk::PipelineStageFlagBits;
            using A = vk::AccessFlagBits;
            context.barrier(commands, S::eComputeShader | S::eTransfer,
                            A::eShaderRead | A::eShaderWrite | A::eTransferRead | A::eTransferWrite, S::eTransfer,
                            A::eTransferWrite);
        }

        // Compute writes visible to compute and to grid.comp's indirect
        // dispatch arguments (kGridGroups, grown by block inserts).
        void computeToIndirect(const compute::Context &context, const vk::CommandBuffer commands) {
            using S = vk::PipelineStageFlagBits;
            using A = vk::AccessFlagBits;
            context.barrier(commands, S::eComputeShader, A::eShaderWrite, S::eComputeShader | S::eDrawIndirect,
                            A::eShaderRead | A::eShaderWrite | A::eIndirectCommandRead);
        }
    }

    Material Material::water() {
        return Material{.density = 1000.0f, .viscosity = 0.001f, .flowIndex = 1.0f, .yieldStress = 0.0f,
                        .bulkModulus = 50000.0f, .tensileStrength = 20.0f, .surfaceTension = 0.072f,
                        .shearModulus = 0.0f};
    }

    Material Material::blood() {
        return Material{.density = 1060.0f, .viscosity = 0.02f, .flowIndex = 1.0f, .yieldStress = 0.0f,
                        .bulkModulus = 53000.0f, .tensileStrength = 30.0f, .surfaceTension = 0.058f,
                        .shearModulus = 0.0f};
    }

    Material Material::honey() {
        return Material{.density = 1420.0f, .viscosity = 10.0f, .flowIndex = 1.0f, .yieldStress = 0.0f,
                        .bulkModulus = 70000.0f, .tensileStrength = 200.0f, .surfaceTension = 0.05f,
                        .shearModulus = 0.0f};
    }

    Material Material::gelatin() {
        return Material{.density = 1050.0f, .viscosity = 2.0f, .flowIndex = 1.0f, .yieldStress = 800.0f,
                        .bulkModulus = 50000.0f, .tensileStrength = 2000.0f, .surfaceTension = 0.05f,
                        .shearModulus = 4000.0f, .fractureStretch = 2.2f};
    }

    std::vector<compute::KernelSpec> MpmSolver::kernels() {
        std::vector<compute::KernelSpec> specs{
            {"mpm/emit.comp", 9, 0},
            {"mpm/keys.comp", 6, sizeof(CountPush)},
            {"mpm/gather.comp", 16, sizeof(CountPush)},
            {"mpm/grid.comp", 6, sizeof(SubstepPush)},
            {"mpm/p2g.comp", 12, sizeof(SubstepPush)},
            {"mpm/g2p.comp", 16, sizeof(SubstepPush)},
            {"mpm/spray_keys.comp", 7, sizeof(CountPush)},
            {"mpm/spray_gather.comp", 11, sizeof(CountPush)},
            {"mpm/spray_pair.comp", 6, sizeof(CountPush)},
            {"mpm/spray_step.comp", 10, sizeof(CountPush)},
        };
        const auto sort = compute::RadixSort::kernels();
        specs.insert(specs.end(), sort.begin(), sort.end());
        return specs;
    }

    MpmSolver::MpmSolver(compute::Context &context, Settings settings)
        : context_{context}, settings_{settings},
          tableSize_{std::bit_ceil(std::max(settings.maxBlocks, 64u) * 2u)},
          sort_{context, std::max(settings.capacity, 1u)},
          readback_{context, (kHeaderWords + 8ull * std::max(settings.maxColliders, 1u) +
                              kImpactWords * static_cast<vk::DeviceSize>(std::max(settings.maxImpacts, 1u))) * 4ull},
          profiler_{context}, spraySort_{context, std::max(settings.sprayCapacity, 1u)} {
        if (settings_.capacity == 0 || !(settings_.cellSize > 0.0f))
            throw std::invalid_argument("MpmSolver needs a capacity and a positive cell size");
        settings_.maxBlocks = std::max(settings_.maxBlocks, 64u);
        // The kernels keep a bit for each in a uvec4.
        settings_.maxColliders = std::clamp(settings_.maxColliders, 1u, 128u);
        settings_.smallSubsteps = std::max(settings_.smallSubsteps, 1u);
        settings_.maxImpacts = std::max(settings_.maxImpacts, 1u);
        settings_.maxSubsteps = std::max(settings_.maxSubsteps, 1u);
        settings_.sprayCapacity = std::max(settings_.sprayCapacity, 1u);
        settings_.dropsPerParticle = std::max(settings_.dropsPerParticle, 1u);
        // grid.comp runs 4 blocks per workgroup, at most 65535 groups.
        if (tableSize_ / 4 > 65535)
            throw std::invalid_argument("MpmSolver: too many grid blocks");
        const vk::DeviceSize n = settings_.capacity;
        for (ParticleSet &set : sets_) {
            set.positions = deviceBuffer(context_, n * 16);
            set.velocities = deviceBuffer(context_, n * 16);
            set.affine = deviceBuffer(context_, n * 48);
            set.attributes = deviceBuffer(context_, n * 16);
            set.strain = deviceBuffer(context_, n * 32);
            set.surface = deviceBuffer(context_, n * 16);
        }
        sortKeys_ = deviceBuffer(context_, n * 4);
        sortValues_ = deviceBuffer(context_, n * 4);
        hashKeys_ = deviceBuffer(context_, tableSize_ * 4ull);
        blockSlots_ = deviceBuffer(context_, tableSize_ * 4ull);
        for (compute::Buffer &grid : grids_)
            grid = deviceBuffer(context_, tableSize_ * 64ull * 16ull);
        report_ = deviceBuffer(context_, readback_.capacity());
        render_ = deviceBuffer(context_, n * 32);
        nearby_ = deviceBuffer(context_, n * 16);
        // The bulk's draw per material, then the spray's (kSprayDraws).
        draws_ = deviceBuffer(context_, 2ull * kMaxSlots * 16ull);
        const vk::DeviceSize drops = settings_.sprayCapacity;
        sprayPositions_ = deviceBuffer(context_, drops * 16);
        sprayVelocities_ = deviceBuffer(context_, drops * 16);
        sortedPositions_ = deviceBuffer(context_, drops * 16);
        sortedVelocities_ = deviceBuffer(context_, drops * 16);
        sprayKeys_ = deviceBuffer(context_, drops * 4);
        sprayValues_ = deviceBuffer(context_, drops * 4);
        sprayPartners_ = deviceBuffer(context_, drops * 4);
        sprayCells_ = deviceBuffer(context_, 2ull * kSprayKeys * 4ull);
        sprayRender_ = deviceBuffer(context_, drops * 32);
        for (uint32_t slot = 0; slot < compute::Context::kSlots; ++slot) {
            params_.emplace_back(context_.device(), paramsBytes(settings_.maxColliders), compute::Memory::Shared);
            uploads_.emplace_back(context_.device(), n * sizeof(EmitParticle), compute::Memory::Shared);
            sprayUploads_.emplace_back(context_.device(), drops * sizeof(GpuSprayDrop), compute::Memory::Shared);
        }
        // Zeroed state: no particles, an empty report, nothing to draw, and
        // the all-zero grid accumulator P2G expects (grid.comp keeps it so).
        context_.submitAndWait([&](const vk::CommandBuffer commands) {
            for (const compute::Buffer &grid : grids_)
                context_.fill(commands, grid, 0u);
            context_.fill(commands, report_, 0u);
            context_.fill(commands, draws_, 0u);
            context_.fill(commands, render_, 0u);
            context_.fill(commands, sprayRender_, 0u);
        });
    }

    MpmSolver::~MpmSolver() = default;

    float MpmSolver::particleVolume() const noexcept {
        const float spacing = particleSpacing();
        return spacing * spacing * spacing;
    }

    uint32_t MpmSolver::addMaterial(const Material &material) {
        if (materials_.size() >= kMaxMaterials)
            throw std::length_error("MpmSolver holds at most 15 materials");
        materials_.push_back(material);
        return static_cast<uint32_t>(materials_.size() - 1);
    }

    void MpmSolver::setMaterial(const uint32_t id, const Material &material) {
        materials_.at(id) = material;
    }

    void MpmSolver::emit(const std::span<const EmitParticle> particles) {
        for (const EmitParticle &particle : particles) {
            if (pending_.size() >= settings_.capacity)
                break;
            if (particle.material >= materials_.size())
                throw std::invalid_argument("MpmSolver::emit: unknown material");
            pending_.push_back(particle);
            pendingSpeed_ = std::max(pendingSpeed_, glm::length(particle.velocity));
        }
    }

    void MpmSolver::emitSpray(const std::span<const SprayDrop> drops) {
        for (const SprayDrop &drop : drops) {
            if (pendingSpray_.size() >= settings_.sprayCapacity)
                break;
            if (drop.material >= materials_.size())
                throw std::invalid_argument("MpmSolver::emitSpray: unknown material");
            if (!(drop.diameter > 0.0f))
                continue;
            pendingSpray_.push_back(drop);
        }
    }

    double MpmSolver::sprayReservoir() const noexcept {
        uint64_t units = static_cast<uint64_t>(pendingSpawns_) * particleUnits();
        for (const SprayReservoir &reservoir : reservoirs_)
            units += reservoir.units;
        return static_cast<double>(units) * kSprayVolumeUnit;
    }

    std::vector<MpmSolver::SprayState> MpmSolver::downloadSpray() {
        std::vector<SprayState> out;
        compute::Buffer words{context_.device(), 4, compute::Memory::Readback};
        context_.submitAndWait([&](const vk::CommandBuffer commands) {
            context_.copy(commands, compute::BufferRange{report_, kSprayCountWord * 4ull, 4}, words, 4);
        });
        uint32_t count = 0;
        std::memcpy(&count, words.mapped(), 4);
        count = std::min(count, settings_.sprayCapacity);
        if (count == 0)
            return out;
        compute::Buffer positions{context_.device(), count * 16ull, compute::Memory::Readback};
        compute::Buffer velocities{context_.device(), count * 16ull, compute::Memory::Readback};
        context_.submitAndWait([&](const vk::CommandBuffer commands) {
            context_.copy(commands, sprayPositions_, positions, count * 16ull);
            context_.copy(commands, sprayVelocities_, velocities, count * 16ull);
        });
        const auto *p = static_cast<const uint32_t *>(positions.mapped());
        const auto *v = static_cast<const uint32_t *>(velocities.mapped());
        for (uint32_t i = 0; i < count; ++i) {
            if (p[4 * i + 3] == 0)
                continue; // merged away, deposited or absorbed this frame
            SprayState drop;
            drop.position = glm::vec3{std::bit_cast<float>(p[4 * i]), std::bit_cast<float>(p[4 * i + 1]),
                                      std::bit_cast<float>(p[4 * i + 2])};
            drop.volume = static_cast<double>(p[4 * i + 3]) * kSprayVolumeUnit;
            drop.velocity = glm::vec3{std::bit_cast<float>(v[4 * i]), std::bit_cast<float>(v[4 * i + 1]),
                                      std::bit_cast<float>(v[4 * i + 2])};
            drop.material = v[4 * i + 3] & 15u;
            out.push_back(drop);
        }
        return out;
    }

    void MpmSolver::removeOutside(const glm::vec3 min, const glm::vec3 max) {
        removal_ = std::pair{min, max};
    }

    std::optional<float> MpmSolver::softened(const float dt) const {
        if (bound_ + pending_.size() > settings_.smallBody ||
            std::ranges::any_of(materials_, [](const Material &m) { return m.shearModulus > 0.0f; }))
            return std::nullopt;
        const auto steps = static_cast<float>(std::min(settings_.smallSubsteps, settings_.maxSubsteps));
        return 0.6f * settings_.cellSize * steps / dt;
    }

    uint32_t MpmSolver::substepsFor(const StepParams &params) const {
        const float h = settings_.cellSize;
        const float speed = std::max(lastMaxSpeed_, pendingSpeed_) + glm::length(params.gravity) * params.dt;
        float wave = 0.0f;
        float limit = std::numeric_limits<float>::max();
        float elasticWave = 0.0f;
        for (const Material &m : materials_) {
            const float rho = std::max(m.density, 1.0f);
            const float materialWave = std::sqrt(std::max(m.bulkModulus + 4.0f / 3.0f * m.shearModulus, 0.0f) / rho);
            wave = std::max(wave, materialWave);
            if (m.shearModulus > 0.0f)
                elasticWave = std::max(elasticWave, materialWave);
            if (m.viscosity > 0.0f && m.flowIndex == 1.0f)
                limit = std::min(limit, settings_.viscousSafety * rho * h * h / (6.0f * m.viscosity));
            if (m.surfaceTension > 0.0f)
                limit = std::min(limit, std::sqrt(rho * h * h * h / (2.0f * std::numbers::pi_v<float> * m.surfaceTension)));
        }
        limit = std::min(limit, settings_.cfl * h / std::max(speed + wave, 1.0e-3f));
        // The rest wave speed alone is at the measured stability edge for
        // gelatin. Compression hardens the Tait law and stretching hardens
        // the elastic law, so leave additional margin on the solid path.
        if (elasticWave > 0.0f)
            limit = std::min(limit, 0.4f * h / std::max(speed + elasticWave, 1.0e-3f));
        const auto steps = static_cast<uint32_t>(std::ceil(params.dt / limit - 1.0e-4f));
        return std::clamp(steps, 1u, softened(params.dt) ? std::min(settings_.smallSubsteps, settings_.maxSubsteps)
                                                          : settings_.maxSubsteps);
    }

    void MpmSolver::writeParams(const uint32_t slot, const StepParams &params, const uint32_t emitted,
                                const glm::vec3 origin, const uint32_t sprayEmitted, const float sprayCell) {
        auto *bytes = static_cast<std::byte *>(params_[slot].mapped());
        const float h = settings_.cellSize;
        const float volume = particleVolume();
        const uint32_t colliders = std::min<uint32_t>(static_cast<uint32_t>(params.colliders.size()),
                                                       settings_.maxColliders);
        GpuHeader header{};
        header.origin = glm::vec4{origin, h};
        header.gravity = glm::vec4{params.gravity, params.dt};
        const Container &box = params.container;
        header.boxMin = glm::vec4{box.min, box.friction};
        header.boxMax = glm::vec4{box.max, std::clamp(box.stickiness, 0.0f, 1.0f)};
        if (removal_) {
            header.removeMin = glm::vec4{removal_->first, 1.0f};
            header.removeMax = glm::vec4{removal_->second, 0.0f};
        }
        header.removeMax.w = std::bit_cast<float>(params.absorbMask);
        header.counts = glm::uvec4{colliders, box.enabled ? (box.walls & Container::kAllWalls) : 0u, tableSize_ - 1u,
                                   settings_.maxBlocks};
        header.sizes = glm::uvec4{settings_.maxImpacts, emitted, settings_.capacity, settings_.maxColliders};
        header.scales = glm::vec4{volume, 1000.0f * volume, settings_.impactSpeed, settings_.maxSpeed};
        const float radius = std::cbrt(3.0f * volume / (4.0f * std::numbers::pi_v<float>)) * settings_.radiusScale;
        header.tuning = glm::vec4{settings_.viscousSafety, radius, h, std::bit_cast<float>(removeMask_)};
        header.spray = glm::vec4{std::bit_cast<float>(params.sprayMask), sprayCell, settings_.breakupSpeed,
                                 std::bit_cast<float>(settings_.maxBreakups)};
        header.sprayCounts = glm::uvec4{sprayEmitted, settings_.sprayCapacity, settings_.dropsPerParticle,
                                        particleUnits()};
        const auto waters = std::min<std::size_t>(params.waters.size(), StepParams::kMaxWaters);
        header.waterInfo = glm::vec4{std::bit_cast<float>(static_cast<uint32_t>(waters)),
                                     std::bit_cast<float>(params.waterMask), params.waterDepth, 0.0f};
        for (std::size_t i = 0; i < waters; ++i) {
            const StepParams::Water &w = params.waters[i];
            header.waterRect[i] = glm::vec4{w.min, w.max};
            header.waterPlane[i] = glm::vec4{w.level, w.slopeX, w.slopeZ, 0.0f};
        }
        std::memcpy(bytes, &header, sizeof header);
        bytes += sizeof header;

        // Given its substeps by the caller (tests, tools), nothing is softened.
        const std::optional<float> sound = params.substeps == 0 ? softened(params.dt) : std::nullopt;
        std::array<GpuMaterial, kMaxSlots> gpuMaterials{};
        for (std::size_t i = 0; i < materials_.size(); ++i) {
            const Material &m = materials_[i];
            gpuMaterials[i].a = glm::vec4{std::clamp(m.density, 1.0f, 4000.0f), std::max(m.viscosity, 0.0f),
                                          std::clamp(m.flowIndex, 0.1f, 2.0f), std::max(m.yieldStress, 0.0f)};
            gpuMaterials[i].b = glm::vec4{std::max(sound ? std::min(m.bulkModulus, std::max(m.density, 1.0f) * *sound * *sound)
                                                              : m.bulkModulus, 0.0f), std::max(m.tensileStrength, 0.0f),
                                          std::max(m.surfaceTension, 0.0f), std::max(m.shearModulus, 0.0f)};
            gpuMaterials[i].elastic = glm::vec4{m.fractureStretch, 0.0f, 0.0f, 0.0f};
        }
        std::memcpy(bytes, gpuMaterials.data(), sizeof gpuMaterials);
        bytes += sizeof gpuMaterials;

        uint32_t planes = 0;
        for (uint32_t i = 0; i < colliders; ++i) {
            const Collider &c = params.colliders[i];
            const glm::quat q = glm::normalize(c.rotation);
            float radius = -1.0f;
            ColliderShape shape = c.shape;
            uint32_t firstPlane = 0, planeCount = 0;
            if (shape == ColliderShape::Hull) {
                // Planes go after the colliders, five to a GpuCollider entry.
                if (c.hull.empty() || planes + c.hull.size() > kMaxHullPlanes) {
                    // Nothing to hold or no room: a ball its bounding radius
                    // wide is the best left.
                    shape = ColliderShape::Sphere;
                } else {
                    firstPlane = planes;
                    planeCount = static_cast<uint32_t>(c.hull.size());
                    for (const glm::vec4 &plane : c.hull) {
                        const uint32_t k = planes++;
                        auto *entry = reinterpret_cast<glm::vec4 *>(bytes + (settings_.maxColliders + k / 5u) *
                                                                             sizeof(GpuCollider));
                        entry[k % 5u] = plane;
                    }
                }
            }
            switch (c.shape) {
                case ColliderShape::Sphere: radius = std::abs(c.extents.x); break;
                case ColliderShape::Box: radius = glm::length(c.extents); break;
                case ColliderShape::Capsule: radius = std::abs(c.extents.x) + std::abs(c.extents.y); break;
                case ColliderShape::Plane: break;
                case ColliderShape::Hull: radius = std::abs(c.extents.x); break;
            }
            const GpuCollider gpu{
                .position = glm::vec4{c.position, radius},
                .rotation = glm::vec4{q.x, q.y, q.z, q.w},
                .extents = glm::vec4{c.extents, std::max(c.friction, 0.0f)},
                .velocity = glm::vec4{c.velocity, std::clamp(c.stickiness, 0.0f, 1.0f)},
                .angular = glm::vec4{c.angularVelocity, 0.0f},
                .meta = glm::uvec4{static_cast<uint32_t>(shape), (c.absorbs ? 1u : 0u) | (c.smears ? 2u : 0u),
                                   firstPlane, planeCount},
            };
            std::memcpy(bytes + i * sizeof(GpuCollider), &gpu, sizeof gpu);
        }
    }

    uint64_t MpmSolver::record(const vk::CommandBuffer commands, const StepParams &params) {
        if (!(params.dt > 0.0f))
            throw std::invalid_argument("MpmSolver::record: dt must be positive");
        const uint64_t frame = ++frame_;
        const uint32_t slot = static_cast<uint32_t>(frame % compute::Context::kSlots);
        const float h = settings_.cellSize;
        const auto emitted = static_cast<uint32_t>(std::min<std::size_t>(pending_.size(), settings_.capacity));
        if (emitted > 0)
            std::memcpy(uploads_[slot].mapped(), pending_.data(), emitted * sizeof(EmitParticle));
        const uint32_t substeps = params.substeps > 0 ? params.substeps : substepsFor(params);
        // The grid's origin snapped to whole blocks one block below the
        // domain, so node positions never shift between frames.
        const float blockSize = 4.0f * h;
        const glm::vec3 origin = (glm::floor(params.domainMin / blockSize) - 1.0f) * blockSize;

        // The spray's uploads in the kernels' layout (whole volume units).
        const auto sprayEmitted =
            static_cast<uint32_t>(std::min<std::size_t>(pendingSpray_.size(), settings_.sprayCapacity));
        float spraySpeed = lastSprayMaxSpeed_;
        if (sprayEmitted > 0) {
            auto *out = static_cast<GpuSprayDrop *>(sprayUploads_[slot].mapped());
            for (uint32_t i = 0; i < sprayEmitted; ++i) {
                const SprayDrop &drop = pendingSpray_[i];
                const double d = drop.diameter;
                const double units = std::round(std::numbers::pi / 6.0 * d * d * d / kSprayVolumeUnit);
                out[i] = GpuSprayDrop{drop.position, static_cast<uint32_t>(std::clamp(units, 1.0, 2147483647.0)),
                                      drop.velocity, (drop.material & 15u) | ((drop.group & 0xFFFFFFu) << 8)};
                spraySpeed = std::max(spraySpeed, glm::length(drop.velocity));
            }
        }
        // The merge search's cell: drops that meet this frame start within
        // their relative travel (twice the fastest drop's) of each other, so
        // they are in neighbouring cells.
        const float sprayCell = std::clamp(2.0f * spraySpeed * params.dt + 0.004f, 0.004f, 0.3f);
        writeParams(slot, params, emitted, origin, sprayEmitted, sprayCell);
        const uint32_t colliders = std::min<uint32_t>(static_cast<uint32_t>(params.colliders.size()),
                                                      settings_.maxColliders);
        bound_ = std::min(settings_.capacity, bound_ + emitted);
        // Bulk particles may break up this frame: room for their drops in
        // the spray's dispatches.
        sprayMask_ = params.sprayMask;
        const uint32_t breakups = sprayMask_ != 0 ? std::min(settings_.maxBreakups, bound_) * settings_.dropsPerParticle : 0u;
        sprayBound_ = std::min(settings_.sprayCapacity, sprayBound_ + sprayEmitted + breakups);
        const bool spray = sprayBound_ > 0;

        const compute::Buffer &paramBuffer = params_[slot];
        const compute::Kernel &grid = context_.kernel("mpm/grid.comp", 6, sizeof(SubstepPush));
        const compute::BufferRange gridGroups{report_, kGridGroupsWord * 4ull, 12};
        profiler_.begin(commands, slot);
        // Everything earlier on the queue (the previous frame, or the
        // constructor's fills) visible to this frame's kernels and to the
        // clear pass's indirect arguments, and the renderer's reads of the
        // previous render buffer and draws (vertex shaders, indirect draws
        // and compute pre-passes) done before this frame rewrites them.
        context_.barrier(commands,
                         vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eTransfer |
                             vk::PipelineStageFlagBits::eVertexShader | vk::PipelineStageFlagBits::eDrawIndirect,
                         vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eTransferWrite,
                         vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eDrawIndirect,
                         vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite |
                             vk::AccessFlagBits::eIndirectCommandRead);
        // Both grids back to zero over the previous frame's blocks (their
        // list and dispatch are still in the report), before the hash that
        // places them is cleared.
        const SubstepPush clear{0.0f, 0u, kClearPass, 0u};
        context_.dispatchIndirect(commands, grid, {grids_[0], grids_[1], blockSlots_, hashKeys_, report_, paramBuffer},
                                  &clear, sizeof clear, gridGroups);
        beforeTransferWrite(context_, commands);
        // Per-frame report words: the block count (word 0), and from
        // kNextCount on the header (grid.comp's indirect dispatch included)
        // and the collider impulses. The live count (word 1) carries over.
        // Then the block hash, which this frame's P2G rebuilds.
        const auto &d = context_.dispatcher();
        // The live spray count (word kSprayCountWord) carries over too.
        commands.fillBuffer(report_.handle(), 0, 4, 0u, d);
        commands.fillBuffer(report_.handle(), 8, (kSprayCountWord - 2) * 4ull, 0u, d);
        commands.fillBuffer(report_.handle(), (kSprayCountWord + 1) * 4ull,
                            (kHeaderWords - kSprayCountWord - 1) * 4ull + colliders * 32ull, 0u, d);
        commands.fillBuffer(hashKeys_.handle(), 0, vk::WholeSize, 0xFFFFFFFFu, d);
        if (spray)
            commands.fillBuffer(sprayCells_.handle(), 0, vk::WholeSize, 0xFFFFFFFFu, d);
        context_.barrier(commands, vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite,
                         vk::PipelineStageFlagBits::eComputeShader,
                         vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite);

        ParticleSet &from = sets_[current_];
        ParticleSet &to = sets_[current_ ^ 1u];
        if (emitted > 0) {
            const compute::Kernel &kernel = context_.kernel("mpm/emit.comp", 9, 0);
            context_.dispatch(commands, kernel,
                              {uploads_[slot], from.positions, from.velocities, from.affine, from.attributes,
                               from.strain, from.surface, report_, paramBuffer},
                              static_cast<const void *>(nullptr), 0, compute::Context::groupsFor(emitted));
            context_.barrier(commands);
        }
        // Compaction and reorder every frame: P2G's shared tiles need the
        // sorted order (sorting every 4th frame instead measured no faster:
        // the substeps lost as much to scattered groups as the sort saved).
        if (bound_ > 0) {
            const compute::Kernel &keys = context_.kernel("mpm/keys.comp", 6, sizeof(CountPush));
            const compute::Kernel &gather = context_.kernel("mpm/gather.comp", 16, sizeof(CountPush));
            const CountPush push{bound_};
            const uint32_t groups = compute::Context::groupsFor(bound_);
            context_.dispatch(commands, keys, {from.positions, from.attributes, report_, paramBuffer, sortKeys_, sortValues_},
                              push, groups);
            context_.barrier(commands);
            profiler_.mark(commands, "prepare");
            sort_.record(commands, sortKeys_, sortValues_, bound_, kSortBits);
            context_.barrier(commands);
            profiler_.mark(commands, "sort");
            context_.dispatch(commands, gather,
                              {from.positions, from.velocities, from.affine, from.attributes, from.strain, from.surface,
                               to.positions, to.velocities, to.affine, to.attributes, to.strain, to.surface,
                               sortValues_, report_, paramBuffer, draws_},
                              push, groups);
            context_.barrier(commands);
            current_ ^= 1u;
            profiler_.mark(commands, "gather");
            const float dt = params.dt / static_cast<float>(substeps);
            const SubstepPush first{dt, 0u, 0u, bound_};
            context_.dispatch(commands, context_.kernel("mpm/p2g.comp", 12, sizeof(SubstepPush)),
                              {to.positions, to.velocities, to.affine, to.attributes, to.strain, to.surface,
                               hashKeys_, grids_[0], report_, paramBuffer, blockSlots_, nearby_},
                              first, groups);
            computeToIndirect(context_, commands);
            profiler_.mark(commands, "p2g");
            for (uint32_t s = 0; s < substeps; ++s)
                recordSubstep(commands, dt, s, s + 1 == substeps);
            if (substeps > 1)
                profiler_.mark(commands, "substeps 2+");
        }
        if (spray)
            recordSpray(commands, slot, bound_ > 0 ? substeps : 0u, sprayBound_);
        // The render buffer and draws ready for the renderer later on the
        // queue: its compute pre-passes, vertex shaders and indirect draws.
        context_.barrier(commands, vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderWrite,
                         vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eVertexShader |
                             vk::PipelineStageFlagBits::eDrawIndirect,
                         vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eIndirectCommandRead);
        readback_.record(commands, report_, readback_.capacity(), frame);
        inFlight_.push_back(FrameInfo{.frame = frame, .emitted = emitted,
                                      .sprayEmitted = sprayEmitted + breakups, .substeps = substeps,
                                      .colliders = colliders});
        pending_.clear();
        pendingSpawns_ = 0;
        pendingSpray_.clear();
        pendingSpeed_ = 0.0f;
        removal_.reset();
        removeMask_ = 0;
        return frame;
    }

    // Substep s: the grid update of grid s % 2 (which P2G filled; it also
    // zeroes the other), then G2P from it, which scatters into the other
    // grid for substep s + 1 unless s is the last.
    void MpmSolver::recordSubstep(const vk::CommandBuffer commands, const float dt, const uint32_t substep,
                                  const bool last) {
        const ParticleSet &set = sets_[current_];
        const compute::Buffer &paramBuffer = params_[frame_ % compute::Context::kSlots];
        const SubstepPush push{dt, substep, last ? 1u : 0u, bound_};
        const bool marks = substep == 0;
        const compute::Buffer &current = grids_[substep & 1u];
        const compute::Buffer &next = grids_[(substep + 1u) & 1u];

        const compute::Kernel &grid = context_.kernel("mpm/grid.comp", 6, sizeof(SubstepPush));
        context_.dispatchIndirect(commands, grid, {current, next, blockSlots_, hashKeys_, report_, paramBuffer},
                                  &push, sizeof push, compute::BufferRange{report_, kGridGroupsWord * 4ull, 12});
        context_.barrier(commands);
        if (marks) profiler_.mark(commands, "grid");
        context_.dispatch(commands, context_.kernel("mpm/g2p.comp", 16, sizeof(SubstepPush)),
                          {set.positions, set.velocities, set.affine, set.attributes, set.strain, set.surface,
                           hashKeys_, current, next, report_, paramBuffer, render_, blockSlots_, sprayPositions_,
                           sprayVelocities_, nearby_},
                          push, compute::Context::groupsFor(bound_));
        computeToIndirect(context_, commands);
        if (marks) profiler_.mark(commands, "g2p");
    }

    // The spray tier's frame (shaders/mpm/spray.glsl), after the bulk's
    // substeps: their last grid (the bulk the drops may fall into) and the
    // drops bulk particles broke up into are in. `substeps` 0: the bulk did
    // not run (its hash is empty, so no drop finds liquid to fall into).
    void MpmSolver::recordSpray(const vk::CommandBuffer commands, const uint32_t slot, const uint32_t substeps,
                                const uint32_t count) {
        const compute::Buffer &paramBuffer = params_[slot];
        const CountPush push{count};
        const uint32_t groups = compute::Context::groupsFor(count);
        const compute::Buffer &grid = grids_[substeps > 0 ? (substeps - 1u) & 1u : 0u];
        context_.dispatch(commands, context_.kernel("mpm/spray_keys.comp", 7, sizeof(CountPush)),
                          {sprayPositions_, sprayVelocities_, sprayUploads_[slot], report_, paramBuffer, sprayKeys_,
                           sprayValues_},
                          push, groups);
        context_.barrier(commands);
        spraySort_.record(commands, sprayKeys_, sprayValues_, count, kSprayKeyBits);
        context_.barrier(commands);
        context_.dispatch(commands, context_.kernel("mpm/spray_gather.comp", 11, sizeof(CountPush)),
                          {sprayPositions_, sprayVelocities_, sprayUploads_[slot], sprayValues_, sprayKeys_,
                           sortedPositions_, sortedVelocities_, sprayCells_, report_, paramBuffer, draws_},
                          push, groups);
        context_.barrier(commands);
        profiler_.mark(commands, "spray sort");
        context_.dispatch(commands, context_.kernel("mpm/spray_pair.comp", 6, sizeof(CountPush)),
                          {sortedPositions_, sortedVelocities_, sprayCells_, sprayPartners_, report_, paramBuffer},
                          push, groups);
        context_.barrier(commands);
        context_.dispatch(commands, context_.kernel("mpm/spray_step.comp", 10, sizeof(CountPush)),
                          {sortedPositions_, sortedVelocities_, sprayPartners_, sprayPositions_, sprayVelocities_,
                           sprayRender_, report_, paramBuffer, hashKeys_, grid},
                          push, groups);
        profiler_.mark(commands, "spray step");
    }

    uint32_t MpmSolver::particleUnits() const noexcept {
        return static_cast<uint32_t>(std::llround(static_cast<double>(particleVolume()) / kSprayVolumeUnit));
    }

    void MpmSolver::retire(const uint64_t frame) {
        readback_.retire(frame);
        if (frame > retired_)
            retired_ = frame;
        const auto result = readback_.take();
        if (!result)
            return;
        const auto *words = reinterpret_cast<const uint32_t *>(result->bytes.data());
        Report report;
        report.frame = result->frame;
        report.activeBlocks = words[0];
        report.particles = words[1];
        float speed = 0.0f;
        std::memcpy(&speed, &words[3], sizeof speed);
        report.maxSpeed = speed;
        const uint32_t impacts = words[4];
        report.impactsDropped = impacts > settings_.maxImpacts ? impacts - settings_.maxImpacts : 0u;
        report.lostBlocks = words[5];
        report.massOverflow = words[6] != 0;
        // kBounds (common.glsl): ordered float bits, the minimum inverted.
        constexpr uint32_t kBoundsWord = 44;
        const auto decode = [](const uint32_t ordered) {
            return std::bit_cast<float>((ordered & 0x80000000u) != 0u ? (ordered & 0x7FFFFFFFu) : ~ordered);
        };
        if (words[kBoundsWord + 3] != 0u) {
            report.hasBounds = true;
            for (int axis = 0; axis < 3; ++axis) {
                report.boundsMin[axis] = decode(~words[kBoundsWord + axis]);
                report.boundsMax[axis] = decode(words[kBoundsWord + 3 + axis]);
            }
        }
        uint32_t colliders = 0;
        for (const FrameInfo &info : inFlight_)
            if (info.frame == result->frame) {
                report.substeps = info.substeps;
                colliders = info.colliders;
            }
        for (uint32_t m = 0; m < kMaxMaterials; ++m) {
            report.materials[m] = MaterialRange{words[24 + m], words[8 + m]};
            report.sprayCounts[m] = words[kSprayCountsWord + m];
        }
        report.sprayDrops = words[kSprayCountWord];
        std::memcpy(&report.sprayMaxSpeed, &words[kSprayMaxSpeedWord], sizeof(float));
        report.sprayBrokenUp = std::min(words[kBrokenUpWord], settings_.maxBreakups);
        report.sprayMerged = words[kSprayMergedWord];
        report.sprayAbsorbed = words[kSprayAbsorbedWord];
        report.sprayDeposited = words[kSprayDepositedWord];
        for (uint32_t c = 0; c < colliders; ++c) {
            const auto *v = reinterpret_cast<const int32_t *>(words + kHeaderWords + c * 8);
            report.colliderImpulses.push_back(ColliderImpulse{
                glm::vec3{static_cast<float>(v[0]), static_cast<float>(v[1]), static_cast<float>(v[2])} / kImpulseScale,
                glm::vec3{static_cast<float>(v[4]), static_cast<float>(v[5]), static_cast<float>(v[6])} / kImpulseScale,
                v[3] != 0,
            });
        }
        const uint32_t kept = std::min(impacts, settings_.maxImpacts);
        report.impacts.resize(kept);
        if (kept > 0)
            std::memcpy(report.impacts.data(), words + kHeaderWords + settings_.maxColliders * 8, kept * sizeof(Impact));
        // Spray absorbed into the bulk: its volume gathers per material, and
        // each whole particle's worth goes back in as a bulk particle where
        // and as fast as a drop last fell in (the drop is gone already; the
        // remainder waits for more).
        const uint32_t unitsPerParticle = particleUnits();
        std::vector<EmitParticle> spawned;
        std::erase_if(report.impacts, [&](const Impact &impact) {
            if (impact.absorbed != kSprayAbsorbedKind)
                return false;
            if (impact.material < kMaxMaterials) {
                SprayReservoir &reservoir = reservoirs_[impact.material];
                reservoir.units += impact.particle;
                reservoir.position = impact.position;
                reservoir.velocity = impact.normal;
                while (reservoir.units >= unitsPerParticle && impact.material < materials_.size()) {
                    reservoir.units -= unitsPerParticle;
                    spawned.push_back(EmitParticle{reservoir.position, impact.material, reservoir.velocity, 0.0f});
                }
                reservoir.volume = static_cast<double>(reservoir.units) * kSprayVolumeUnit;
            }
            return true;
        });
        const std::size_t before = pending_.size();
        emit(spawned);
        pendingSpawns_ += static_cast<uint32_t>(pending_.size() - before);

        // The live count as of that frame, plus what was emitted since.
        uint32_t bound = report.particles;
        uint32_t sprayBound = report.sprayDrops;
        for (const FrameInfo &info : inFlight_)
            if (info.frame > result->frame) {
                bound += info.emitted;
                sprayBound += info.sprayEmitted;
            }
        bound_ = std::min(bound, settings_.capacity);
        sprayBound_ = std::min(sprayBound, settings_.sprayCapacity);
        lastMaxSpeed_ = report.maxSpeed;
        lastSprayMaxSpeed_ = report.sprayMaxSpeed;
        while (!inFlight_.empty() && inFlight_.front().frame <= result->frame)
            inFlight_.pop_front();
        latest_ = std::move(report);
        latestTaken_ = false;
    }

    void MpmSolver::step(const StepParams &params) {
        uint64_t frame = 0;
        context_.submitAndWait([&](const vk::CommandBuffer commands) { frame = record(commands, params); });
        retire(frame);
    }

    std::optional<Report> MpmSolver::takeReport() {
        if (latestTaken_ || !latest_)
            return std::nullopt;
        latestTaken_ = true;
        return latest_;
    }

    std::vector<std::pair<std::string, double>> MpmSolver::timings() {
        if (retired_ == 0)
            return {};
        return profiler_.resolve(static_cast<uint32_t>(retired_ % compute::Context::kSlots));
    }
}
