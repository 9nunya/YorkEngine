#include "render/fluid_anisotropy.hxx"

#include <algorithm>
#include <bit>
#include <stdexcept>

namespace york::render {
    namespace {
        struct PointsPush {
            uint32_t count;
        };
        // fluid_anisotropy.comp's push constants.
        struct AnisotropyPush {
            uint32_t first;
            uint32_t count;
            uint32_t total;
            uint32_t bucketMask;
            float cellSize;
            float support;
            float shutter;
            float maxStretch;
            float maxRatio;
            float smoothing;
            uint32_t run;
            float radiusScale;
        };
        static_assert(sizeof(AnisotropyPush) == 48);
    }

    FluidAnisotropy::FluidAnisotropy(compute::Context &context) : context_{context} {}

    std::vector<compute::KernelSpec> FluidAnisotropy::kernels() {
        std::vector<compute::KernelSpec> specs{{"compute/fluid_points.comp", 2, sizeof(PointsPush)},
                                               {"compute/fluid_anisotropy.comp", 7, sizeof(AnisotropyPush)}};
        const auto hash = compute::SpatialHash::kernels();
        specs.insert(specs.end(), hash.begin(), hash.end());
        return specs;
    }

    void FluidAnisotropy::record(const vk::CommandBuffer commands, const compute::BufferRange &particles,
                                 const compute::BufferRange &ellipsoids, const std::size_t total,
                                 const std::span<const Liquid> liquids, const compute::BufferRange *runs) {
        if (total == 0)
            return;
        if (total > capacity_) {
            // Grown by half again, so a pouring liquid does not remake it
            // every frame. About a bucket a drop, at most 2^16 of them: the
            // hash's sort then takes two 8-bit passes, not three.
            capacity_ = std::max<std::size_t>(total + total / 2, 4096);
            points_ = compute::Buffer{context_.device(), capacity_ * sizeof(glm::vec4), compute::Memory::Device};
            hash_ = std::make_unique<compute::SpatialHash>(
                context_, capacity_, std::min(std::bit_ceil(static_cast<uint32_t>(capacity_)), 65536u));
        }
        // Whatever wrote the particles (a solver earlier in this command
        // buffer) is done before they are read.
        context_.barrier(commands, vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eTransfer,
                         vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eTransferWrite,
                         vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderRead);

        // One hash for every liquid: its cell holds the widest search.
        float cellSize = 0.0f;
        for (const Liquid &liquid : liquids)
            cellSize = std::max(cellSize, liquid.radius * kSupportRadii);
        if (!(cellSize > 0.0f))
            cellSize = 0.01f;

        const auto count = static_cast<uint32_t>(total);
        const compute::Kernel &points = context_.kernel("compute/fluid_points.comp", 2, sizeof(PointsPush));
        const compute::Kernel &shape = context_.kernel("compute/fluid_anisotropy.comp", 7, sizeof(AnisotropyPush));
        // Liquids with their ranges pushed never read the runs binding; any
        // buffer stands in for it.
        const compute::BufferRange runRange = runs != nullptr ? *runs : compute::BufferRange{points_, 0, 16};
        const compute::BufferRange packed{points_, 0, total * sizeof(glm::vec4)};
        context_.dispatch(commands, points, {particles, packed}, PointsPush{count}, compute::Context::groupsFor(total));
        context_.barrier(commands, vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderWrite,
                         vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eTransfer,
                         vk::AccessFlagBits::eShaderRead);
        hash_->record(commands, packed, total, cellSize);

        for (const Liquid &liquid : liquids) {
            if (liquid.count == 0 && liquid.run == kNoRun)
                continue;
            if (liquid.run != kNoRun && runs == nullptr)
                throw std::invalid_argument("FluidAnisotropy: a liquid's run needs the runs buffer");
            const AnisotropyPush push{
                .first = liquid.first,
                .count = liquid.count,
                .total = count,
                .bucketMask = hash_->buckets() - 1u,
                .cellSize = cellSize,
                .support = std::max(liquid.radius, 1.0e-5f) * kSupportRadii,
                .shutter = std::max(liquid.shutter, 0.0f),
                .maxStretch = std::max(liquid.maxStretch, 1.0f),
                .maxRatio = kMaxRatio,
                .smoothing = kSmoothing,
                .run = liquid.run,
                .radiusScale = liquid.radiusScale > 0.0f ? liquid.radiusScale : 1.0f,
            };
            context_.dispatch(commands, shape,
                              {particles, packed, hash_->sortedIndex(), hash_->cellStart(), hash_->cellEnd(),
                               ellipsoids, runRange},
                              push, compute::Context::groupsFor(total));
        }
        context_.barrier(commands, vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderWrite,
                         vk::PipelineStageFlagBits::eVertexShader | vk::PipelineStageFlagBits::eFragmentShader |
                             vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eTransfer,
                         vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eTransferRead);
    }
}
