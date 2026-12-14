#ifndef YORK_COMPUTE_PRIMITIVES_HXX
#define YORK_COMPUTE_PRIMITIVES_HXX

#include <cstddef>
#include <cstdint>
#include <vector>

#include <glm/glm.hpp>

#include "compute/context.hxx"

// Data-parallel building blocks every simulation uses. All are multi-pass
// (no inter-workgroup progress assumed), integer only, and deterministic:
// the same input gives the same bytes on every run.
namespace york::compute {
    // Exclusive prefix sum of uint32 values.
    class Scan {
    public:
        static constexpr std::size_t kBlock = 1024; // values per workgroup

        Scan(Context &context, std::size_t maxCount);
        // The kernels it dispatches (Context::prewarm).
        [[nodiscard]] static std::vector<KernelSpec> kernels();

        // output[i] = input[0] + ... + input[i-1] for i < count. `input` and
        // `output` may be the same buffer. `total`, when given, receives the
        // sum of all `count` values (one uint32).
        void record(vk::CommandBuffer commands, const BufferRange &input, const BufferRange &output,
                    std::size_t count, const BufferRange *total = nullptr);
        [[nodiscard]] std::size_t capacity() const noexcept { return max_; }

    private:
        struct Level {
            Buffer sums;
            Buffer offsets;
        };
        void recordLevel(vk::CommandBuffer commands, const BufferRange &input, const BufferRange &output,
                         std::size_t count, const BufferRange &total, std::size_t depth);

        Context &context_;
        std::size_t max_;
        std::vector<Level> levels_;
        Buffer junkTotal_;
        Buffer noOffsets_;
    };

    // Stable LSD radix sort of uint32 keys carrying uint32 values, 8 bits a
    // pass. At most 65535 * 256 keys.
    class RadixSort {
    public:
        RadixSort(Context &context, std::size_t maxCount);
        // The kernels it dispatches, its Scan's included (Context::prewarm).
        [[nodiscard]] static std::vector<KernelSpec> kernels();

        // Sorts `count` keys (by their low `bits` bits, rounded up to a
        // multiple of 8) and their values in place.
        void record(vk::CommandBuffer commands, const Buffer &keys, const Buffer &values, std::size_t count,
                    uint32_t bits = 32);
        [[nodiscard]] std::size_t capacity() const noexcept { return max_; }

    private:
        Context &context_;
        std::size_t max_;
        Buffer keysSpare_;
        Buffer valuesSpare_;
        Buffer counts_;
        Scan scan_;
    };

    // Points (vec4, xyz used) bucketed into a hashed uniform grid, for
    // neighbour search (shaders/compute/spatial_hash.glsl).
    class SpatialHash {
    public:
        // `buckets` is rounded up to a power of two.
        SpatialHash(Context &context, std::size_t maxPoints, uint32_t buckets);
        // The kernels it dispatches, its sort's included (Context::prewarm).
        [[nodiscard]] static std::vector<KernelSpec> kernels();

        void record(vk::CommandBuffer commands, const BufferRange &points, std::size_t count, float cellSize);

        // Point indices sorted by bucket.
        [[nodiscard]] const Buffer &sortedIndex() const noexcept { return values_; }
        // Each point's bucket, in sorted order.
        [[nodiscard]] const Buffer &sortedBuckets() const noexcept { return keys_; }
        [[nodiscard]] const Buffer &cellStart() const noexcept { return start_; }
        [[nodiscard]] const Buffer &cellEnd() const noexcept { return end_; }
        [[nodiscard]] uint32_t buckets() const noexcept { return buckets_; }

        // The same as hashCell / hashBucket in spatial_hash.glsl.
        [[nodiscard]] static glm::ivec3 cellOf(glm::vec3 point, float cellSize);
        [[nodiscard]] static uint32_t bucketOf(glm::ivec3 cell, uint32_t bucketMask);

    private:
        Context &context_;
        uint32_t buckets_;
        Buffer keys_;
        Buffer values_;
        Buffer start_;
        Buffer end_;
        RadixSort sort_;
    };
}

#endif // YORK_COMPUTE_PRIMITIVES_HXX
