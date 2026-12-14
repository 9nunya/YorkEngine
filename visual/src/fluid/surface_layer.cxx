#include "fluid/surface_layer.hxx"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>

// Design notes (see also shaders/surface/common.glsl).
//
// Dispatches per frame: [remap], deposit, bed, (flux, update) per substep,
// collect: five to eleven, each over every cell of every level at once (a
// cell finds its level from its index), so the dispatch count does not grow
// with the levels. A dry cell with no wet neighbour costs a few loads.
//
// Exact volume: every transfer is whole units taken from one cell (its
// update subtracts its own outflow) and given to another (gathered by a
// same-level neighbour, or added atomically to another level's cell during
// the flux pass). Additions only ever raise a cell's volume, and a cell's
// outflow is limited by what it held when the flux pass read it, so no cell
// goes below zero however the passes interleave.
namespace york::fluid {
    namespace {
        constexpr uint32_t kReportHeader = 160;
        constexpr uint32_t kSpillWords = 8;
        constexpr uint32_t kVolumeWord = 16, kEvaporatedWord = 48, kSoakedWord = 80, kResidueWord = 112;

        struct GpuLevel {
            glm::vec4 place;
            glm::uvec4 dims;
            glm::ivec4 hole;
        };
        static_assert(sizeof(GpuLevel) == 48);
        struct GpuHeader {
            GpuLevel levels[3];
            glm::vec4 step;
            glm::uvec4 counts;
            glm::uvec4 masks;
            glm::uvec4 layerColliders;
            glm::vec4 terrain;
            glm::uvec4 impact;
        };
        static_assert(sizeof(GpuHeader) == 240);
        struct GpuMaterial {
            glm::vec4 a, b, stain, dried;
        };
        static_assert(sizeof(GpuMaterial) == 64);
        struct GpuGround {
            glm::vec4 position, rotation, extents;
        };
        static_assert(sizeof(GpuGround) == 48);
        struct GpuDeposit {
            glm::vec4 positionVolume;
            glm::uvec4 material;
        };
        static_assert(sizeof(GpuDeposit) == 32);
        // The per-cell kernels' push constants (shaders/surface/region.glsl).
        struct RegionPush {
            glm::ivec4 region; // first cell (i, j), width, cells
            glm::uvec4 pass;   // level, substep, dt bits, 0
        };
        static_assert(sizeof(RegionPush) == 32);
        // How far liquid may flow in the frames a report lags behind (m).
        constexpr float kFlowReach = 0.75f;
        struct RemapPush {
            glm::vec4 origin[3];
        };

        constexpr uint32_t kMaxMaterials = 16;

        vk::DeviceSize paramsBytes(const uint32_t ground) {
            return sizeof(GpuHeader) + kMaxMaterials * sizeof(GpuMaterial) + std::max(ground, 1u) * sizeof(GpuGround);
        }

        compute::Buffer deviceBuffer(compute::Context &context, const vk::DeviceSize bytes) {
            return compute::Buffer{context.device(), bytes, compute::Memory::Device};
        }

        uint64_t wide(const uint32_t *words, const uint32_t at) {
            return static_cast<uint64_t>(words[at]) | (static_cast<uint64_t>(words[at + 1]) << 32);
        }
    }

    SurfaceLayer::SurfaceLayer(compute::Context &context, Settings settings)
        : context_{context}, settings_{settings},
          readback_{context, (kReportHeader + kSpillWords * static_cast<vk::DeviceSize>(std::max(settings.maxSpills, 1u))) * 4ull},
          profiler_{context} {
        settings_.maxSpills = std::max(settings_.maxSpills, 1u);
        settings_.maxDeposits = std::max(settings_.maxDeposits, 1u);
        settings_.maxSubsteps = std::max(settings_.maxSubsteps, 1u);
        const float coarsest = settings_.levels[kLevels - 1].cellSize;
        for (uint32_t l = 0; l < kLevels; ++l) {
            const SurfaceLevel &level = settings_.levels[l];
            if (!(level.cellSize > 0.0f) || level.size < 8)
                throw std::invalid_argument("SurfaceLayer: every level needs a positive cell size and 8+ cells");
            // Every square is a whole number of the coarsest cells, so they
            // can all be aligned to it.
            const float span = level.cellSize * static_cast<float>(level.size);
            if (std::abs(span / coarsest - std::round(span / coarsest)) > 1.0e-3f)
                throw std::invalid_argument("SurfaceLayer: a level's span must be a whole number of the coarsest cells");
            if (l + 1 < kLevels) {
                const SurfaceLevel &next = settings_.levels[l + 1];
                const float ratio = next.cellSize / level.cellSize;
                if (ratio < 1.5f || std::abs(ratio - std::round(ratio)) > 1.0e-3f)
                    throw std::invalid_argument("SurfaceLayer: each level's cell must be a whole multiple of the last");
                if (next.cellSize * static_cast<float>(next.size) < span + 4.0f * coarsest)
                    throw std::invalid_argument("SurfaceLayer: each level must reach well past the finer one");
            }
            placements_[l].cellSize = level.cellSize;
            placements_[l].size = level.size;
            placements_[l].first = totalCells_;
            totalCells_ += level.size * level.size;
        }
        const vk::DeviceSize cells = totalCells_;
        // The cells, then each coarse cell's footprints (four uvec4,
        // shaders/surface/detail.glsl).
        const vk::DeviceSize cellBytes = cells * 16 + (cells - placements_[1].first) * 64;
        cells_ = deviceBuffer(context_, cellBytes);
        flux_ = deviceBuffer(context_, cells * 32); // flow (vec4) then outflow units (uvec4)
        spill_ = deviceBuffer(context_, cells * 4);
        scratch_ = deviceBuffer(context_, cellBytes);
        stain_ = deviceBuffer(context_, static_cast<vk::DeviceSize>(settings_.levels[1].size) * settings_.levels[1].size * 4);
        report_ = deviceBuffer(context_, readback_.capacity());
        terrain_ = deviceBuffer(context_, 16);
        for (uint32_t slot = 0; slot < compute::Context::kSlots; ++slot) {
            params_.emplace_back(context_.device(), paramsBytes(settings_.maxGround), compute::Memory::Shared);
            deposits_.emplace_back(context_.device(), settings_.maxDeposits * sizeof(GpuDeposit), compute::Memory::Shared);
        }
        context_.submitAndWait([&](const vk::CommandBuffer commands) {
            context_.fill(commands, cells_, 0u);
            context_.fill(commands, flux_, 0u);
            context_.fill(commands, spill_, 0u);
            context_.fill(commands, stain_, 0u);
            context_.fill(commands, report_, 0u);
            context_.fill(commands, terrain_, 0u);
        });
    }

    SurfaceLayer::~SurfaceLayer() = default;

    std::vector<compute::KernelSpec> SurfaceLayer::kernels() {
        return {
            {"surface/deposit.comp", 5, 0},
            {"surface/bed.comp", 3, sizeof(RegionPush)},
            {"surface/flux.comp", 5, sizeof(RegionPush)},
            {"surface/update.comp", 6, sizeof(RegionPush)},
            {"surface/collect.comp", 5, sizeof(RegionPush)},
            {"surface/remap.comp", 5, sizeof(RemapPush)},
        };
    }

    std::optional<float> SurfaceLayer::bedBelow(const std::span<const Ground> ground, const GroundTerrain *terrain,
                                                 const glm::vec3 point) {
        // The same spans as shaders/surface/bed.comp.
        std::optional<float> best;
        const auto consider = [&](const float low, const float high) {
            if (low > point.y)
                return;
            // A solid holding the point counts with its top, as on the GPU.
            if (!best || high > *best)
                best = high;
        };
        for (const Ground &g : ground) {
            const glm::vec3 c = g.position;
            if (g.shape == ColliderShape::Sphere) {
                const glm::vec2 d{point.x - c.x, point.z - c.z};
                const float r = g.extents.x;
                const float s = r * r - glm::dot(d, d);
                if (s >= 0.0f)
                    consider(c.y - std::sqrt(s), c.y + std::sqrt(s));
            } else if (g.shape == ColliderShape::Plane) {
                const glm::vec3 n = g.rotation * glm::vec3{0.0f, 1.0f, 0.0f};
                if (n.y >= 0.05f)
                    consider(-1.0e9f, c.y - (n.x * (point.x - c.x) + n.z * (point.z - c.z)) / n.y);
            } else {
                const glm::vec3 e = g.shape == ColliderShape::Box
                    ? g.extents : glm::vec3{g.extents.x, g.extents.y + g.extents.x, g.extents.x};
                const glm::quat inverse = glm::inverse(g.rotation);
                const glm::vec3 a = inverse * glm::vec3{point.x - c.x, -c.y, point.z - c.z};
                const glm::vec3 d = inverse * glm::vec3{0.0f, 1.0f, 0.0f};
                float t0 = -1.0e9f, t1 = 1.0e9f;
                bool hit = true;
                for (int k = 0; k < 3 && hit; ++k) {
                    if (std::abs(d[k]) < 1.0e-6f) {
                        hit = std::abs(a[k]) <= e[k];
                        continue;
                    }
                    const float ta = (-e[k] - a[k]) / d[k];
                    const float tb = (e[k] - a[k]) / d[k];
                    t0 = std::max(t0, std::min(ta, tb));
                    t1 = std::min(t1, std::max(ta, tb));
                }
                if (hit && t0 <= t1)
                    consider(t0, t1);
            }
        }
        if (terrain != nullptr && terrain->heights && terrain->resolution > 1 &&
            terrain->heights->size() >= static_cast<std::size_t>(terrain->resolution) * terrain->resolution) {
            const int n = terrain->resolution;
            const float spacing = terrain->size / static_cast<float>(n - 1);
            const glm::vec2 g = (glm::vec2{point.x, point.z} + 0.5f * terrain->size) / spacing;
            if (g.x >= 0.0f && g.y >= 0.0f && g.x <= static_cast<float>(n - 1) && g.y <= static_cast<float>(n - 1)) {
                const int x0 = std::min(static_cast<int>(g.x), n - 2);
                const int z0 = std::min(static_cast<int>(g.y), n - 2);
                const glm::vec2 f = g - glm::vec2{static_cast<float>(x0), static_cast<float>(z0)};
                const std::vector<float> &h = *terrain->heights;
                const float h00 = h[z0 * n + x0], h10 = h[z0 * n + x0 + 1];
                const float h01 = h[(z0 + 1) * n + x0], h11 = h[(z0 + 1) * n + x0 + 1];
                const float height = f.x + f.y <= 1.0f ? h00 + (h10 - h00) * f.x + (h01 - h00) * f.y
                                                       : h11 + (h01 - h11) * (1.0f - f.x) + (h10 - h11) * (1.0f - f.y);
                consider(-1.0e9f, height);
            }
        }
        return best;
    }

    void SurfaceLayer::place(const glm::vec3 focus, std::array<Placement, kLevels> &out) const {
        const float coarsest = settings_.levels[kLevels - 1].cellSize;
        for (uint32_t l = 0; l < kLevels; ++l) {
            const float span = settings_.levels[l].cellSize * static_cast<float>(settings_.levels[l].size);
            const glm::vec2 corner = glm::vec2{focus.x, focus.z} - glm::vec2{0.5f * span};
            out[l] = placements_[l];
            out[l].origin = glm::round(corner / coarsest) * coarsest;
        }
    }

    void SurfaceLayer::writeParams(const uint32_t slot, const SurfaceStep &step, const float dt, const uint32_t deposits,
                                   const uint32_t flags) {
        auto *bytes = static_cast<std::byte *>(params_[slot].mapped());
        GpuHeader header{};
        for (uint32_t l = 0; l < kLevels; ++l) {
            const Placement &p = placements_[l];
            GpuLevel &level = header.levels[l];
            level.place = glm::vec4{p.origin, p.cellSize, 1.0f / p.cellSize};
            const uint32_t ratio = l + 1 < kLevels
                ? static_cast<uint32_t>(std::lround(placements_[l + 1].cellSize / p.cellSize)) : 0u;
            level.dims = glm::uvec4{p.size, p.first, ratio, 0u};
            if (l > 0) {
                const Placement &fine = placements_[l - 1];
                const glm::ivec2 lo{glm::round((fine.origin - p.origin) / p.cellSize)};
                const int cells = static_cast<int>(std::lround(fine.cellSize * static_cast<float>(fine.size) / p.cellSize));
                level.hole = glm::ivec4{lo, lo + glm::ivec2{cells}};
            }
        }
        const auto ground = static_cast<uint32_t>(std::min<std::size_t>(step.ground.size(), settings_.maxGround));
        const bool impacts = step.solver != nullptr;
        header.step = glm::vec4{dt, step.gravity, step.dt, 0.0f};
        header.counts = glm::uvec4{totalCells_, ground, deposits, impacts ? 1u : 0u};
        header.masks = glm::uvec4{step.clearMask, settings_.maxSpills, flags, seed_};
        header.layerColliders = glm::uvec4{step.layerColliders[0], step.layerColliders[1], step.layerColliders[2],
                                           step.layerColliders[3]};
        if (terrainResolution_ > 1)
            header.terrain = glm::vec4{terrainSize_, static_cast<float>(terrainResolution_), terrainPorosity_, 1.0f};
        if (impacts)
            header.impact = glm::uvec4{step.solver->impactWords(), step.solver->settings().maxImpacts, 0u, 0u};
        std::memcpy(bytes, &header, sizeof header);

        GpuMaterial materials[kMaxMaterials]{};
        for (std::size_t m = 0; m < std::min<std::size_t>(step.materials.size(), kMaxMaterials); ++m) {
            const SurfaceMaterial &s = step.materials[m];
            materials[m].a = glm::vec4{std::max(s.poolDepth, 0.0f), std::max(s.filmDepth, 0.0f),
                                       std::max(s.viscosity, 1.0e-8f), std::max(s.evaporation, 0.0f)};
            materials[m].b = glm::vec4{std::clamp(s.solids, 0.0f, 1.0f), std::clamp(s.staining, 0.0f, 1.0f), 0.0f, 0.0f};
            materials[m].stain = glm::vec4{s.stainColor, 0.0f};
            materials[m].dried = glm::vec4{s.driedColor, 0.0f};
        }
        std::memcpy(bytes + sizeof header, materials, sizeof materials);

        auto *out = reinterpret_cast<GpuGround *>(bytes + sizeof header + sizeof materials);
        for (uint32_t g = 0; g < ground; ++g) {
            const Ground &shape = step.ground[g];
            out[g] = GpuGround{
                glm::vec4{shape.position, std::clamp(shape.porosity, 0.0f, 1.0f)},
                glm::vec4{shape.rotation.x, shape.rotation.y, shape.rotation.z, shape.rotation.w},
                glm::vec4{shape.extents, static_cast<float>(static_cast<uint32_t>(shape.shape))},
            };
        }
    }

    uint64_t SurfaceLayer::record(const vk::CommandBuffer commands, const SurfaceStep &step) {
        using S = vk::PipelineStageFlagBits;
        using A = vk::AccessFlagBits;
        const uint64_t frame = ++frame_;
        const uint32_t slot = static_cast<uint32_t>(frame % compute::Context::kSlots);
        const float dt = std::max(step.dt, 0.0f);
        const uint32_t substeps = dt > 0.0f
            ? std::clamp(static_cast<uint32_t>(std::ceil(dt / settings_.maxSubstep - 1.0e-4f)), 1u, settings_.maxSubsteps) : 0u;
        const float sub = substeps > 0 ? dt / static_cast<float>(substeps) : 0.0f;
        seed_ = seed_ * 1664525u + 1013904223u;

        // Re-centre once the focus has wandered from the finest level's middle.
        std::array<Placement, kLevels> before = placements_;
        bool remap = false;
        {
            std::array<Placement, kLevels> wanted;
            place(step.focus, wanted);
            const Placement &fine = placements_[0];
            const glm::vec2 middle = fine.origin + glm::vec2{0.5f * fine.cellSize * static_cast<float>(fine.size)};
            if (!placed_) {
                placements_ = wanted;
                placed_ = true;
            } else if (glm::distance(middle, glm::vec2{step.focus.x, step.focus.z}) > settings_.recentre &&
                       wanted[0].origin != placements_[0].origin) {
                placements_ = wanted;
                remap = true;
            }
        }

        // The terrain's heights, when they changed.
        if (step.terrain != nullptr && step.terrain->heights && step.terrain->resolution > 1 &&
            step.terrain->version != terrainVersion_) {
            const auto count = static_cast<vk::DeviceSize>(step.terrain->resolution) * step.terrain->resolution;
            if (step.terrain->heights->size() >= count) {
                const vk::DeviceSize bytes = count * 4;
                compute::Buffer staging{context_.device(), bytes, compute::Memory::Shared};
                std::memcpy(staging.mapped(), step.terrain->heights->data(), bytes);
                if (terrain_.size() < bytes) {
                    // The old one may still be read by a frame in flight.
                    terrainStaging_.push_back(std::move(terrain_));
                    terrain_ = deviceBuffer(context_, bytes);
                }
                context_.barrier(commands, S::eComputeShader, A::eShaderRead, S::eTransfer, A::eTransferWrite);
                context_.copy(commands, staging, terrain_, bytes);
                // Kept until no frame in flight can still be copying from it.
                terrainStaging_.push_back(std::move(staging));
                while (terrainStaging_.size() > 2 * compute::Context::kSlots)
                    terrainStaging_.pop_front();
                terrainVersion_ = step.terrain->version;
                terrainResolution_ = step.terrain->resolution;
                terrainSize_ = step.terrain->size;
                terrainPorosity_ = step.terrain->porosity;
            }
        } else if (step.terrain == nullptr && terrainResolution_ != 0) {
            terrainResolution_ = 0;
            terrainVersion_ = 0;
        }

        uint32_t flags = 0;
        if (step.groundVersion != groundVersion_) {
            groundVersion_ = step.groundVersion;
            flags |= 1u;
        }
        const auto deposits = static_cast<uint32_t>(std::min<std::size_t>(step.deposits.size(), settings_.maxDeposits));
        auto *uploads = static_cast<GpuDeposit *>(deposits_[slot].mapped());
        for (uint32_t i = 0; i < deposits; ++i) {
            const SurfaceDeposit &d = step.deposits[i];
            uploads[i] = GpuDeposit{glm::vec4{d.position, std::max(d.volume, 0.0f)}, glm::uvec4{d.material, 0u, 0u, 0u}};
        }
        writeParams(slot, step, sub, deposits, flags);
        const compute::Buffer &params = params_[slot];
        const uint32_t groups = compute::Context::groupsFor(totalCells_);

        // Where the per-cell kernels run: round where liquid was (the newest
        // report, grown by how far it can have flowed since), where it is
        // put this frame, and where the solver's liquid may settle, in every
        // level (each grown by two of the coarsest cells, so a transfer
        // across levels always lands in a rectangle that is stepped).
        // Everywhere after a re-centring (the stain map is rebuilt) and when
        // a liquid is cleared (its residue may lie anywhere).
        std::array<glm::ivec4, kLevels> regions{};
        {
            bool any = false;
            glm::vec2 lo{0.0f}, hi{0.0f};
            const auto take = [&](const glm::vec2 a, const glm::vec2 b) {
                lo = any ? glm::min(lo, a) : a;
                hi = any ? glm::max(hi, b) : b;
                any = true;
            };
            if (wetBounds_)
                take(wetBounds_->first - kFlowReach, wetBounds_->second + kFlowReach);
            for (uint32_t i = 0; i < deposits; ++i) {
                const glm::vec2 at{step.deposits[i].position.x, step.deposits[i].position.z};
                take(at - 0.1f, at + 0.1f);
            }
            if (step.hint)
                take(glm::vec2{step.hint->first.x, step.hint->first.z} - 0.1f,
                     glm::vec2{step.hint->second.x, step.hint->second.z} + 0.1f);
            const float grow = 2.0f * settings_.levels[kLevels - 1].cellSize;
            for (uint32_t l = 0; l < kLevels; ++l) {
                const Placement &p = placements_[l];
                const int n = static_cast<int>(p.size);
                glm::ivec2 a{0}, b{n};
                if (!remap && step.clearMask == 0) {
                    if (!any) {
                        a = b = glm::ivec2{0};
                    } else {
                        a = glm::clamp(glm::ivec2{glm::floor((lo - grow - p.origin) / p.cellSize)} - 2, 0, n);
                        b = glm::clamp(glm::ivec2{glm::ceil((hi + grow - p.origin) / p.cellSize)} + 2, 0, n);
                    }
                }
                const glm::ivec2 size = glm::max(b - a, glm::ivec2{0});
                regions[l] = glm::ivec4{a, size.x, size.x * size.y};
            }
        }
        // One dispatch per level with cells to run over.
        const auto perLevel = [&](const char *name, const uint32_t bindings,
                                  const std::initializer_list<compute::BufferRange> buffers, const uint32_t substep) {
            const compute::Kernel &kernel = context_.kernel(name, bindings, sizeof(RegionPush));
            for (uint32_t l = 0; l < kLevels; ++l) {
                if (regions[l].w <= 0)
                    continue;
                const RegionPush push{regions[l], glm::uvec4{l, substep, std::bit_cast<uint32_t>(sub), 0u}};
                context_.dispatch(commands, kernel, buffers, push,
                                  compute::Context::groupsFor(static_cast<uint32_t>(regions[l].w)));
            }
        };

        profiler_.begin(commands, slot);
        // The previous frame's work (and the renderer's reads of the cells
        // and the stain map) done before this frame changes them.
        context_.barrier(commands, S::eComputeShader | S::eTransfer | S::eVertexShader | S::eFragmentShader,
                         A::eShaderWrite | A::eTransferWrite | A::eShaderRead | A::eTransferRead,
                         S::eComputeShader | S::eTransfer,
                         A::eShaderRead | A::eShaderWrite | A::eTransferRead | A::eTransferWrite);
        commands.fillBuffer(report_.handle(), 0, vk::WholeSize, 0u, context_.dispatcher());
        if (remap) {
            commands.fillBuffer(scratch_.handle(), 0, vk::WholeSize, 0u, context_.dispatcher());
            context_.barrier(commands, S::eTransfer, A::eTransferWrite, S::eComputeShader, A::eShaderRead | A::eShaderWrite);
            RemapPush push{};
            for (uint32_t l = 0; l < kLevels; ++l)
                push.origin[l] = glm::vec4{before[l].origin, 0.0f, 0.0f};
            context_.dispatch(commands, context_.kernel("surface/remap.comp", 5, sizeof(RemapPush)),
                              {cells_, spill_, scratch_, params, report_}, push, groups);
            context_.barrier(commands, S::eComputeShader, A::eShaderWrite, S::eTransfer, A::eTransferRead | A::eTransferWrite);
            vk::BufferCopy region{0, 0, cells_.size()};
            commands.copyBuffer(scratch_.handle(), cells_.handle(), region, context_.dispatcher());
            commands.fillBuffer(spill_.handle(), 0, vk::WholeSize, 0u, context_.dispatcher());
            commands.fillBuffer(flux_.handle(), 0, vk::WholeSize, 0u, context_.dispatcher());
        }
        context_.barrier(commands, S::eTransfer, A::eTransferWrite, S::eComputeShader, A::eShaderRead | A::eShaderWrite);
        if (remap)
            profiler_.mark(commands, "surface remap");

        const uint32_t impacts = step.solver != nullptr ? step.solver->settings().maxImpacts : 0u;
        if (deposits + impacts > 0) {
            const compute::Buffer &source = step.solver != nullptr ? step.solver->reportBuffer() : cells_;
            context_.dispatch(commands, context_.kernel("surface/deposit.comp", 5, 0),
                              {cells_, params, deposits_[slot], source, report_}, static_cast<const void *>(nullptr), 0u,
                              compute::Context::groupsFor(deposits + impacts));
            context_.barrier(commands);
        }
        perLevel("surface/bed.comp", 3, {cells_, params, terrain_}, 0);
        context_.barrier(commands);
        profiler_.mark(commands, "surface deposit+bed");
        const compute::BufferRange flow{flux_, 0, static_cast<vk::DeviceSize>(totalCells_) * 16};
        const compute::BufferRange outs{flux_, static_cast<vk::DeviceSize>(totalCells_) * 16,
                                        static_cast<vk::DeviceSize>(totalCells_) * 16};
        for (uint32_t s = 0; s < substeps; ++s) {
            perLevel("surface/flux.comp", 5, {cells_, flow, outs, spill_, params}, s);
            context_.barrier(commands);
            perLevel("surface/update.comp", 6, {cells_, flow, outs, spill_, params, report_}, s);
            context_.barrier(commands);
        }
        profiler_.mark(commands, "surface flow");
        perLevel("surface/collect.comp", 5, {cells_, spill_, params, report_, stain_}, 0);
        profiler_.mark(commands, "surface collect");
        // The cells and the stain map ready for the renderer's shaders and
        // copies later on the queue.
        context_.barrier(commands, S::eComputeShader, A::eShaderWrite,
                         S::eComputeShader | S::eVertexShader | S::eFragmentShader | S::eTransfer,
                         A::eShaderRead | A::eTransferRead);
        readback_.record(commands, report_, readback_.capacity(), frame);
        deposited_.emplace_back(frame, deposits > 0 || impacts > 0);
        if (deposits > 0)
            active_ = true;
        return frame;
    }

    void SurfaceLayer::retire(const uint64_t frame) {
        readback_.retire(frame);
        if (frame > retired_)
            retired_ = frame;
        const auto result = readback_.take();
        if (!result)
            return;
        const auto *words = reinterpret_cast<const uint32_t *>(result->bytes.data());
        SurfaceReport report;
        report.frame = result->frame;
        report.wetCells = words[0];
        report.lost = static_cast<double>(wide(words, 2)) * kVolumeUnit;
        report.maxDepth = std::bit_cast<float>(words[10]);
        const auto decode = [](const uint32_t ordered) {
            return std::bit_cast<float>((ordered & 0x80000000u) != 0u ? (ordered & 0x7FFFFFFFu) : ~ordered);
        };
        if (words[4 + 3] != 0u) {
            report.hasBounds = true;
            for (int axis = 0; axis < 3; ++axis) {
                report.boundsMin[axis] = decode(~words[4 + axis]);
                report.boundsMax[axis] = decode(words[4 + 3 + axis]);
            }
            wetBounds_ = std::pair{glm::vec2{report.boundsMin.x, report.boundsMin.z},
                                   glm::vec2{report.boundsMax.x, report.boundsMax.z}};
        } else {
            wetBounds_.reset();
        }
        bool holds = false;
        for (uint32_t m = 0; m < 15; ++m) {
            report.volume[m] = static_cast<double>(wide(words, kVolumeWord + 2 * m)) * kVolumeUnit;
            report.evaporated[m] = static_cast<double>(wide(words, kEvaporatedWord + 2 * m)) * kVolumeUnit;
            report.soaked[m] = static_cast<double>(wide(words, kSoakedWord + 2 * m)) * kVolumeUnit;
            report.residue[m] = static_cast<double>(wide(words, kResidueWord + 2 * m)) * kVolumeUnit;
            evaporatedTotal_[m] += report.evaporated[m];
            soakedTotal_[m] += report.soaked[m];
            holds = holds || report.volume[m] > 0.0;
        }
        const uint32_t spills = std::min(words[1], settings_.maxSpills);
        report.spills.reserve(spills);
        for (uint32_t s = 0; s < spills; ++s) {
            const uint32_t *w = words + kReportHeader + s * kSpillWords;
            SurfaceSpill spill;
            spill.position = glm::vec3{std::bit_cast<float>(w[0]), std::bit_cast<float>(w[1]), std::bit_cast<float>(w[2])};
            spill.units = w[3];
            spill.velocity = glm::vec3{std::bit_cast<float>(w[4]), std::bit_cast<float>(w[5]), std::bit_cast<float>(w[6])};
            spill.material = w[7];
            report.spills.push_back(spill);
        }
        // Liquid left in the cells, or deposits the report does not cover yet.
        while (!deposited_.empty() && deposited_.front().first <= result->frame)
            deposited_.pop_front();
        bool pending = false;
        for (const auto &[recorded, any] : deposited_)
            pending = pending || any;
        // Damp cells (no liquid, still drying) keep it stepping too.
        report.dampCells = words[11];
        active_ = holds || pending || words[1] > 0 || words[11] > 0;
        latest_ = std::move(report);
        latestTaken_ = false;
    }

    void SurfaceLayer::step(const SurfaceStep &step) {
        uint64_t frame = 0;
        context_.submitAndWait([&](const vk::CommandBuffer commands) { frame = record(commands, step); });
        retire(frame);
    }

    std::optional<SurfaceReport> SurfaceLayer::takeReport() {
        if (latestTaken_ || !latest_)
            return std::nullopt;
        latestTaken_ = true;
        return latest_;
    }

    std::vector<std::pair<std::string, double>> SurfaceLayer::timings() {
        if (retired_ == 0)
            return {};
        return profiler_.resolve(static_cast<uint32_t>(retired_ % compute::Context::kSlots));
    }

    std::vector<SurfaceLayer::CellState> SurfaceLayer::download(const uint32_t level) {
        const Placement &p = placements_.at(level);
        const vk::DeviceSize count = static_cast<vk::DeviceSize>(p.size) * p.size;
        compute::Buffer copy{context_.device(), count * 16, compute::Memory::Readback};
        context_.submitAndWait([&](const vk::CommandBuffer commands) {
            context_.copy(commands, compute::BufferRange{cells_, p.first * 16ull, count * 16}, copy, count * 16);
        });
        const auto *words = static_cast<const uint32_t *>(copy.mapped());
        const double area = static_cast<double>(p.cellSize) * p.cellSize;
        std::vector<CellState> out(count);
        for (vk::DeviceSize i = 0; i < count; ++i) {
            const uint32_t *c = words + i * 4;
            CellState &s = out[i];
            s.depth = static_cast<double>(c[0]) * kVolumeUnit / area;
            s.bed = (c[3] & (1u << 8)) != 0u ? std::bit_cast<float>(c[1]) : std::numeric_limits<float>::quiet_NaN();
            s.residue = static_cast<double>(c[2]) * kVolumeUnit / area;
            const uint32_t material = c[3] & 15u;
            s.material = material == 0 ? 15u : material - 1u;
        }
        return out;
    }
}
