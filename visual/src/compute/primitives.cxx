#include "compute/primitives.hxx"

#include <algorithm>
#include <bit>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace york::compute {
    namespace {
        struct ScanReducePush {
            uint32_t count;
        };
        struct ScanBlockPush {
            uint32_t count;
            uint32_t hasOffsets;
        };
        struct RadixPush {
            uint32_t count;
            uint32_t shift;
            uint32_t blocks;
        };
        struct HashKeysPush {
            uint32_t count;
            uint32_t bucketMask;
            float cellSize;
        };
        struct HashRangesPush {
            uint32_t count;
        };

        void append(std::vector<KernelSpec> &to, const std::vector<KernelSpec> &from) {
            to.insert(to.end(), from.begin(), from.end());
        }

        std::size_t blocksOf(const std::size_t count, const std::size_t per) { return (count + per - 1) / per; }
        constexpr std::size_t kMaxGroups = 65535;
    }

    // ---- Scan ---------------------------------------------------------------

    std::vector<KernelSpec> Scan::kernels() {
        return {{"compute/scan_reduce.comp", 2, sizeof(ScanReducePush)},
                {"compute/scan_block.comp", 4, sizeof(ScanBlockPush)}};
    }

    std::vector<KernelSpec> RadixSort::kernels() {
        std::vector<KernelSpec> specs{{"compute/radix_histogram.comp", 2, sizeof(RadixPush)},
                                      {"compute/radix_scatter.comp", 5, sizeof(RadixPush)}};
        append(specs, Scan::kernels());
        return specs;
    }

    std::vector<KernelSpec> SpatialHash::kernels() {
        std::vector<KernelSpec> specs{{"compute/hash_keys.comp", 3, sizeof(HashKeysPush)},
                                      {"compute/hash_ranges.comp", 3, sizeof(HashRangesPush)}};
        append(specs, RadixSort::kernels());
        return specs;
    }

    Scan::Scan(Context &context, const std::size_t maxCount)
        : context_{context}, max_{std::max<std::size_t>(maxCount, 1)} {
        if (blocksOf(max_, kBlock) > kMaxGroups)
            throw std::invalid_argument("Scan: too many values");
        // One level of block sums per factor of 1024 until a single block.
        for (std::size_t count = max_; count > kBlock;) {
            const std::size_t blocks = blocksOf(count, kBlock);
            const vk::DeviceSize bytes = blocks * sizeof(uint32_t);
            levels_.push_back(Level{Buffer{context_.device(), bytes, Memory::Device},
                                    Buffer{context_.device(), bytes, Memory::Device}});
            count = blocks;
        }
        junkTotal_ = Buffer{context_.device(), 16, Memory::Device};
        noOffsets_ = Buffer{context_.device(), 16, Memory::Device};
    }

    void Scan::record(const vk::CommandBuffer commands, const BufferRange &input, const BufferRange &output,
                      const std::size_t count, const BufferRange *total) {
        if (count > max_)
            throw std::invalid_argument("Scan: more values than its capacity");
        if (count == 0)
            return;
        recordLevel(commands, input, output, count, total ? *total : BufferRange{junkTotal_}, 0);
    }

    void Scan::recordLevel(const vk::CommandBuffer commands, const BufferRange &input, const BufferRange &output,
                           const std::size_t count, const BufferRange &total, const std::size_t depth) {
        const Kernel &reduce = context_.kernel("compute/scan_reduce.comp", 2, sizeof(ScanReducePush));
        const Kernel &block = context_.kernel("compute/scan_block.comp", 4, sizeof(ScanBlockPush));
        const auto blocks = static_cast<uint32_t>(blocksOf(count, kBlock));
        if (blocks == 1) {
            context_.dispatch(commands, block, {input, output, noOffsets_, total},
                              ScanBlockPush{static_cast<uint32_t>(count), 0u}, 1);
            return;
        }
        Level &level = levels_.at(depth);
        context_.dispatch(commands, reduce, {input, level.sums}, ScanReducePush{static_cast<uint32_t>(count)}, blocks);
        context_.barrier(commands);
        recordLevel(commands, level.sums, level.offsets, blocks, junkTotal_, depth + 1);
        context_.barrier(commands);
        context_.dispatch(commands, block, {input, output, level.offsets, total},
                          ScanBlockPush{static_cast<uint32_t>(count), 1u}, blocks);
    }

    // ---- RadixSort ----------------------------------------------------------

    RadixSort::RadixSort(Context &context, const std::size_t maxCount)
        : context_{context}, max_{std::max<std::size_t>(maxCount, 1)},
          scan_{context, 256 * blocksOf(std::max<std::size_t>(maxCount, 1), 256)} {
        if (blocksOf(max_, 256) > kMaxGroups)
            throw std::invalid_argument("RadixSort: too many keys");
        const vk::DeviceSize bytes = max_ * sizeof(uint32_t);
        keysSpare_ = Buffer{context_.device(), bytes, Memory::Device};
        valuesSpare_ = Buffer{context_.device(), bytes, Memory::Device};
        counts_ = Buffer{context_.device(), 256 * blocksOf(max_, 256) * sizeof(uint32_t), Memory::Device};
    }

    void RadixSort::record(const vk::CommandBuffer commands, const Buffer &keys, const Buffer &values,
                           const std::size_t count, const uint32_t bits) {
        if (count > max_)
            throw std::invalid_argument("RadixSort: more keys than its capacity");
        if (count < 2)
            return;
        const Kernel &histogram = context_.kernel("compute/radix_histogram.comp", 2, sizeof(RadixPush));
        const Kernel &scatter = context_.kernel("compute/radix_scatter.comp", 5, sizeof(RadixPush));
        const auto blocks = static_cast<uint32_t>(blocksOf(count, 256));
        const uint32_t passes = std::clamp((bits + 7u) / 8u, 1u, 4u);
        const Buffer *keysIn = &keys, *valuesIn = &values;
        const Buffer *keysOut = &keysSpare_, *valuesOut = &valuesSpare_;
        for (uint32_t pass = 0; pass < passes; ++pass) {
            const RadixPush push{static_cast<uint32_t>(count), pass * 8u, blocks};
            context_.dispatch(commands, histogram, {*keysIn, counts_}, push, blocks);
            context_.barrier(commands);
            const std::size_t bins = 256u * blocks;
            scan_.record(commands, counts_, counts_, bins);
            context_.barrier(commands);
            context_.dispatch(commands, scatter, {*keysIn, *valuesIn, *keysOut, *valuesOut, counts_}, push, blocks);
            context_.barrier(commands);
            std::swap(keysIn, keysOut);
            std::swap(valuesIn, valuesOut);
        }
        // An odd number of passes leaves the result in the spares.
        if (keysIn != &keys) {
            const vk::DeviceSize bytes = count * sizeof(uint32_t);
            context_.copy(commands, *keysIn, keys, bytes);
            context_.copy(commands, *valuesIn, values, bytes);
        }
    }

    // ---- SpatialHash --------------------------------------------------------

    SpatialHash::SpatialHash(Context &context, const std::size_t maxPoints, const uint32_t buckets)
        : context_{context}, buckets_{std::bit_ceil(std::max(buckets, 256u))}, sort_{context, maxPoints} {
        const vk::DeviceSize points = std::max<std::size_t>(maxPoints, 1) * sizeof(uint32_t);
        keys_ = Buffer{context_.device(), points, Memory::Device};
        values_ = Buffer{context_.device(), points, Memory::Device};
        start_ = Buffer{context_.device(), buckets_ * sizeof(uint32_t), Memory::Device};
        end_ = Buffer{context_.device(), buckets_ * sizeof(uint32_t), Memory::Device};
    }

    void SpatialHash::record(const vk::CommandBuffer commands, const BufferRange &points, const std::size_t count,
                             const float cellSize) {
        if (!(cellSize > 0.0f))
            throw std::invalid_argument("SpatialHash: cell size must be positive");
        context_.fill(commands, start_, 0xFFFFFFFFu);
        context_.fill(commands, end_, 0u);
        if (count == 0)
            return;
        const Kernel &keys = context_.kernel("compute/hash_keys.comp", 3, sizeof(HashKeysPush));
        const Kernel &ranges = context_.kernel("compute/hash_ranges.comp", 3, sizeof(HashRangesPush));
        const auto n = static_cast<uint32_t>(count);
        context_.dispatch(commands, keys, {points, keys_, values_}, HashKeysPush{n, buckets_ - 1u, cellSize},
                          Context::groupsFor(count));
        context_.barrier(commands);
        sort_.record(commands, keys_, values_, count, static_cast<uint32_t>(std::bit_width(buckets_ - 1u)));
        context_.barrier(commands);
        context_.dispatch(commands, ranges, {keys_, start_, end_}, HashRangesPush{n}, Context::groupsFor(count));
        context_.barrier(commands);
    }

    glm::ivec3 SpatialHash::cellOf(const glm::vec3 point, const float cellSize) {
        return glm::ivec3(glm::floor(point / cellSize));
    }

    uint32_t SpatialHash::bucketOf(const glm::ivec3 cell, const uint32_t bucketMask) {
        const uint32_t h = (static_cast<uint32_t>(cell.x) * 73856093u) ^ (static_cast<uint32_t>(cell.y) * 19349663u) ^
                           (static_cast<uint32_t>(cell.z) * 83492791u);
        return h & bucketMask;
    }
}
