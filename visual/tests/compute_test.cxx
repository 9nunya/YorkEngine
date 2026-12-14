#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "compute/context.hxx"
#include "compute/primitives.hxx"
#include "compute/readback.hxx"
#include "render/device.hxx"

// YorkCompute on a headless device (no window): scan, radix sort, spatial
// hash and readback, each against a CPU reference. Exits 77 (skipped) when
// the machine has no Vulkan device.
namespace {
    constexpr int kSkip = 77;
    using namespace york;

    void check(const bool condition, const std::string &message) {
        if (!condition)
            throw std::runtime_error(message);
    }

    template <class T>
    compute::Buffer upload(compute::Context &context, const std::vector<T> &values) {
        compute::Buffer buffer{context.device(), std::max<std::size_t>(values.size(), 1) * sizeof(T), compute::Memory::Shared};
        std::memcpy(buffer.mapped(), values.data(), values.size() * sizeof(T));
        return buffer;
    }

    template <class T>
    std::vector<T> download(compute::Context &context, const compute::Buffer &source, const std::size_t count) {
        compute::Buffer staging{context.device(), std::max<std::size_t>(count, 1) * sizeof(T), compute::Memory::Readback};
        context.submitAndWait([&](const vk::CommandBuffer commands) {
            context.copy(commands, source, staging, count * sizeof(T));
        });
        std::vector<T> values(count);
        std::memcpy(values.data(), staging.mapped(), count * sizeof(T));
        return values;
    }

    void testScan(compute::Context &context, std::mt19937 &random) {
        // Sizes on both sides of every block boundary, and a 3-level one.
        for (const std::size_t count : {1ul, 7ul, 1024ul, 1025ul, 5000ul, 1048576ul + 3ul}) {
            std::vector<uint32_t> values(count);
            for (uint32_t &v : values) v = random() % 1000;
            compute::Buffer input = upload(context, values);
            compute::Buffer output{context.device(), count * sizeof(uint32_t), compute::Memory::Device};
            compute::Buffer total{context.device(), 16, compute::Memory::Device};
            compute::Scan scan{context, count};
            const compute::BufferRange totalRange{total};
            context.submitAndWait([&](const vk::CommandBuffer commands) {
                scan.record(commands, input, output, count, &totalRange);
            });
            const auto gpu = download<uint32_t>(context, output, count);
            uint32_t running = 0;
            for (std::size_t i = 0; i < count; ++i) {
                check(gpu[i] == running, "scan of " + std::to_string(count) + " differs at " + std::to_string(i));
                running += values[i];
            }
            check(download<uint32_t>(context, total, 1)[0] == running, "scan total of " + std::to_string(count));
            // In place gives the same.
            context.submitAndWait([&](const vk::CommandBuffer commands) {
                scan.record(commands, input, input, count);
            });
            check(download<uint32_t>(context, input, count) == gpu, "in-place scan of " + std::to_string(count));
        }
    }

    void testSort(compute::Context &context, std::mt19937 &random) {
        for (const std::size_t count : {2ul, 255ul, 257ul, 100000ul, 1000000ul}) {
            std::vector<uint32_t> keys(count), values(count);
            // Few distinct keys in the low bits checks stability hard.
            for (std::size_t i = 0; i < count; ++i) {
                keys[i] = random() & (i % 2 ? 0xFFFFFFFFu : 0x3Fu);
                values[i] = static_cast<uint32_t>(i);
            }
            compute::Buffer keyBuffer = upload(context, keys);
            compute::Buffer valueBuffer = upload(context, values);
            compute::RadixSort sort{context, count};
            context.submitAndWait([&](const vk::CommandBuffer commands) {
                sort.record(commands, keyBuffer, valueBuffer, count);
            });
            std::vector<std::size_t> order(count);
            std::iota(order.begin(), order.end(), 0);
            std::ranges::stable_sort(order, [&](const std::size_t a, const std::size_t b) { return keys[a] < keys[b]; });
            const auto gpuKeys = download<uint32_t>(context, keyBuffer, count);
            const auto gpuValues = download<uint32_t>(context, valueBuffer, count);
            for (std::size_t i = 0; i < count; ++i) {
                check(gpuKeys[i] == keys[order[i]], "sort of " + std::to_string(count) + ": key at " + std::to_string(i));
                check(gpuValues[i] == order[i], "sort of " + std::to_string(count) + " is not stable at " + std::to_string(i));
            }
        }
        // 24-bit sort (odd pass count, result copied back).
        std::vector<uint32_t> keys(3000), values(3000);
        for (std::size_t i = 0; i < keys.size(); ++i) {
            keys[i] = random() & 0xFFFFFFu;
            values[i] = static_cast<uint32_t>(i);
        }
        compute::Buffer keyBuffer = upload(context, keys);
        compute::Buffer valueBuffer = upload(context, values);
        compute::RadixSort sort{context, keys.size()};
        context.submitAndWait([&](const vk::CommandBuffer commands) {
            sort.record(commands, keyBuffer, valueBuffer, keys.size(), 24);
        });
        const auto gpuKeys = download<uint32_t>(context, keyBuffer, keys.size());
        check(std::ranges::is_sorted(gpuKeys), "24-bit sort is not sorted");
    }

    void testHash(compute::Context &context, std::mt19937 &random) {
        constexpr std::size_t count = 50000;
        constexpr float cell = 0.1f;
        std::uniform_real_distribution<float> spread{-3.0f, 3.0f};
        std::vector<glm::vec4> points(count);
        for (glm::vec4 &p : points) p = glm::vec4{spread(random), spread(random) * 0.3f, spread(random), 1.0f};
        compute::Buffer pointBuffer = upload(context, points);
        compute::SpatialHash hash{context, count, 65536};
        context.submitAndWait([&](const vk::CommandBuffer commands) {
            hash.record(commands, pointBuffer, count, cell);
        });
        const uint32_t mask = hash.buckets() - 1u;
        const auto index = download<uint32_t>(context, hash.sortedIndex(), count);
        const auto start = download<uint32_t>(context, hash.cellStart(), hash.buckets());
        const auto end = download<uint32_t>(context, hash.cellEnd(), hash.buckets());
        // Every point is listed exactly once, inside its own bucket's range.
        std::vector<char> seen(count, 0);
        for (uint32_t b = 0; b < hash.buckets(); ++b) {
            if (start[b] == 0xFFFFFFFFu) {
                check(end[b] == 0, "empty bucket has an end");
                continue;
            }
            check(start[b] < end[b] && end[b] <= count, "bad bucket range");
            for (uint32_t k = start[b]; k < end[b]; ++k) {
                const uint32_t i = index[k];
                check(i < count && !seen[i], "point listed twice or out of range");
                seen[i] = 1;
                const uint32_t own = compute::SpatialHash::bucketOf(compute::SpatialHash::cellOf(glm::vec3{points[i]}, cell), mask);
                check(own == b, "point in the wrong bucket");
            }
        }
        check(std::ranges::all_of(seen, [](const char s) { return s != 0; }), "a point is missing from the hash");
    }

    void testReadback(compute::Context &context) {
        std::vector<uint32_t> values(1000);
        std::iota(values.begin(), values.end(), 7u);
        compute::Buffer source = upload(context, values);
        compute::Readback readback{context, values.size() * sizeof(uint32_t)};
        check(!readback.take(), "nothing to take before any copy");
        for (uint64_t frame = 1; frame <= 3; ++frame)
            context.submitAndWait([&](const vk::CommandBuffer commands) {
                readback.record(commands, source, values.size() * sizeof(uint32_t), frame);
            });
        check(!readback.take(), "nothing is ready before it is retired");
        readback.retire(2);
        const auto result = readback.take();
        check(result && result->frame == 2, "the newest retired frame is taken");
        check(std::memcmp(result->bytes.data(), values.data(), result->bytes.size()) == 0, "readback bytes differ");
        check(!readback.take(), "a frame is taken once");
    }
}

int main() {
    std::unique_ptr<render::Device> device;
    try {
        device = std::make_unique<render::Device>();
        device->initialize();
    } catch (const std::exception &error) {
        std::cerr << "no headless Vulkan device, skipping: " << error.what() << '\n';
        return kSkip;
    }
    try {
        compute::Context context{*device};
        std::mt19937 random{1234};
        testScan(context, random);
        testSort(context, random);
        testHash(context, random);
        testReadback(context);
        compute::Profiler profiler{context};
        std::cout << "compute tests passed (timestamps " << (profiler.supported() ? "on" : "off") << ")\n";
    } catch (const std::exception &error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
