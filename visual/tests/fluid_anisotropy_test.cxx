#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "compute/context.hxx"
#include "compute/readback.hxx"
#include "render/device.hxx"
#include "render/fluid_anisotropy.hxx"
#include "render/render_frame.hxx"

// The fluid renderer's anisotropy pre-pass (FluidAnisotropy) on a headless
// device: the ellipsoid each drop gets for shapes whose answer is known,
//   - a single-file stream: long along the stream, thin across it, and a
//     sparse one (drops 3 radii apart) still joined; a pair stays two drops
//   - a flat sheet: flat across its normal
//   - a slow drop on its own: a sphere of its radius
//   - a fast drop on its own: swept along its motion by |v| * shutter
//   - a lone drop of another liquid beside a stream: untouched by it
// and the GPU time of the pass for 32k drops, a body and a spray (timestamps).
using namespace york;

namespace {
    constexpr int kSkip = 77;

    void require(const bool condition, const std::string &message) {
        if (!condition)
            throw std::runtime_error(message);
    }

    struct Result {
        std::vector<render::FluidEllipsoid> ellipsoids;
        double milliseconds{-1.0};
    };

    Result run(compute::Context &context, const std::vector<render::FluidParticle> &particles,
               const std::vector<render::FluidAnisotropy::Liquid> &liquids, const int repeats = 1) {
        const std::size_t count = particles.size();
        compute::Buffer input{context.device(), count * sizeof(render::FluidParticle), compute::Memory::Shared};
        std::memcpy(input.mapped(), particles.data(), count * sizeof(render::FluidParticle));
        compute::Buffer output{context.device(), count * sizeof(render::FluidEllipsoid), compute::Memory::Device};
        compute::Buffer readback{context.device(), count * sizeof(render::FluidEllipsoid), compute::Memory::Readback};
        render::FluidAnisotropy anisotropy{context};
        compute::Profiler profiler{context};
        // Every repeat in one submission, so the GPU is busy (clocked up)
        // as it is in a frame; the median repeat is reported.
        std::vector<double> times;
        context.submitAndWait([&](const vk::CommandBuffer commands) {
            profiler.begin(commands, 0);
            for (int repeat = 0; repeat < repeats; ++repeat) {
                anisotropy.record(commands, input, output, count, liquids);
                profiler.mark(commands, "anisotropy");
            }
            context.copy(commands, output, readback, count * sizeof(render::FluidEllipsoid));
        });
        for (const auto &[label, ms] : profiler.resolve(0))
            if (label == "anisotropy")
                times.push_back(ms);
        Result result;
        result.ellipsoids.resize(count);
        std::memcpy(result.ellipsoids.data(), readback.mapped(), count * sizeof(render::FluidEllipsoid));
        if (!times.empty()) {
            std::sort(times.begin(), times.end());
            result.milliseconds = times[times.size() / 2];
        }
        return result;
    }

    render::FluidParticle drop(const glm::vec3 position, const float radius, const glm::vec3 velocity = {}) {
        return {glm::vec4{position, radius}, glm::vec4{velocity, 0.0f}};
    }

    void describe(const std::string &what, const render::FluidEllipsoid &e) {
        std::cout << what << ": centre (" << e.centreRadius.x << ", " << e.centreRadius.y << ", " << e.centreRadius.z
                  << ") r " << e.centreRadius.w << ", axes";
        for (const glm::vec4 &axis : e.axes)
            std::cout << " [" << axis.x << ' ' << axis.y << ' ' << axis.z << " | " << axis.w << ']';
        std::cout << '\n';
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
        constexpr float r = 0.01f;
        constexpr float shutter = 1.0f / 120.0f;

        // A vertical stream, drops 1.2 radii apart, falling at 2 m/s.
        {
            std::vector<render::FluidParticle> stream;
            for (int i = 0; i < 40; ++i)
                stream.push_back(drop({0.0f, 1.2f * r * static_cast<float>(i), 0.0f}, r, {0.0f, -2.0f, 0.0f}));
            const Result result = run(context, stream, {{.first = 0, .count = 40, .radius = r, .shutter = shutter}});
            const render::FluidEllipsoid &middle = result.ellipsoids[20];
            describe("stream, middle drop", middle);
            require(std::abs(middle.axes[0].y) > 0.98f, "a stream drop's longest axis is not along the stream");
            require(middle.axes[0].w / middle.axes[2].w >= 3.5f, "a stream drop is not elongated");
            require(middle.axes[2].w <= 0.8f * r, "a stream drop is not thin across the stream");
            const float volume = middle.axes[0].w * middle.axes[1].w * middle.axes[2].w;
            require(std::abs(volume / (r * r * r) - 1.0f) < 0.35f, "a stream drop does not keep its volume");
        }
        // A sparse stream (drops 3 radii apart, as a falling stream thins):
        // still one filament, each drop reaching the next.
        {
            std::vector<render::FluidParticle> stream;
            for (int i = 0; i < 30; ++i)
                stream.push_back(drop({0.0f, 3.0f * r * static_cast<float>(i), 0.0f}, r));
            const Result result = run(context, stream, {{.first = 0, .count = 30, .radius = r, .shutter = shutter}});
            const render::FluidEllipsoid &middle = result.ellipsoids[15];
            describe("sparse stream, middle drop", middle);
            require(std::abs(middle.axes[0].y) > 0.98f, "a sparse stream drop's longest axis is not along it");
            require(middle.axes[0].w >= 1.5f * r, "a sparse stream's drops do not reach each other");
        }
        // A pair of drops 3 radii apart: two drops, not a capsule.
        {
            const Result result = run(context, {drop({0.0f, 0.0f, 0.0f}, r), drop({3.0f * r, 0.0f, 0.0f}, r)},
                                      {{.first = 0, .count = 2, .radius = r, .shutter = shutter}});
            describe("one of a pair", result.ellipsoids[0]);
            require(result.ellipsoids[0].axes[0].w / result.ellipsoids[0].axes[2].w < 1.01f, "a pair of drops merged");
        }
        // A flat sheet in the x-z plane, one drop thick.
        {
            std::vector<render::FluidParticle> sheet;
            for (int x = -10; x <= 10; ++x)
                for (int z = -10; z <= 10; ++z)
                    sheet.push_back(drop({1.2f * r * static_cast<float>(x), 0.0f, 1.2f * r * static_cast<float>(z)}, r));
            const auto count = static_cast<uint32_t>(sheet.size());
            const Result result = run(context, sheet, {{.first = 0, .count = count, .radius = r, .shutter = shutter}});
            const render::FluidEllipsoid &middle = result.ellipsoids[count / 2];
            describe("sheet, middle drop", middle);
            require(std::abs(middle.axes[2].y) > 0.98f, "a sheet drop's shortest axis is not the sheet's normal");
            require(middle.axes[1].w / middle.axes[2].w >= 3.0f, "a sheet drop is not flat");
        }
        // A slow drop and a fast one, each on its own; and a lone drop of a
        // second liquid right beside a stream of the first.
        {
            std::vector<render::FluidParticle> drops{
                drop({0.0f, 0.0f, 0.0f}, r, {0.2f, 0.0f, 0.0f}),
                drop({1.0f, 0.0f, 0.0f}, r, {10.0f, 0.0f, 0.0f}),
            };
            for (int i = 0; i < 20; ++i)
                drops.push_back(drop({2.0f, 1.2f * r * static_cast<float>(i), 0.0f}, r));
            drops.push_back(drop({2.0f + 1.2f * r, 1.2f * r * 10.0f, 0.0f}, r));
            const Result result = run(context, drops,
                                      {{.first = 0, .count = 22, .radius = r, .shutter = shutter},
                                       {.first = 22, .count = 1, .radius = r, .shutter = shutter}});
            const render::FluidEllipsoid &slow = result.ellipsoids[0];
            const render::FluidEllipsoid &fast = result.ellipsoids[1];
            const render::FluidEllipsoid &other = result.ellipsoids[22];
            describe("slow drop", slow);
            describe("fast drop", fast);
            describe("other liquid's drop", other);
            require(slow.axes[0].w / slow.axes[2].w < 1.1f, "a slow drop is not round");
            const float expected = r + 0.5f * 10.0f * shutter;
            require(std::abs(fast.axes[0].x) > 0.99f, "a fast drop is not swept along its motion");
            require(std::abs(fast.axes[0].w - expected) < 0.02f * expected, "a fast drop's sweep is not |v| * shutter");
            require(std::abs(fast.axes[2].w - r) < 0.02f * r, "a fast drop's width is not its radius");
            require(other.axes[0].w / other.axes[2].w < 1.01f, "another liquid's drops shaped this one");
        }
        // 32k drops: a ball of liquid, spaced as a solver keeps them.
        {
            std::vector<render::FluidParticle> ball;
            const float spacing = 1.25f * r;
            for (int x = -20; x <= 20; ++x)
                for (int y = -20; y <= 20; ++y)
                    for (int z = -20; z <= 20; ++z) {
                        const glm::vec3 p = glm::vec3{x, y, z} * spacing;
                        if (glm::length(p) <= 20.0f * spacing && ball.size() < 32768)
                            ball.push_back(drop(p, r, {0.0f, -1.0f, 0.0f}));
                    }
            const auto count = static_cast<uint32_t>(ball.size());
            const Result result =
                run(context, ball, {{.first = 0, .count = count, .radius = r, .shutter = shutter}}, 20);
            std::cout << "anisotropy pass for " << count << " drops: ";
            if (result.milliseconds >= 0.0)
                std::cout << result.milliseconds << " ms GPU (median of 20 back to back)\n";
            else
                std::cout << "no compute timestamps on this device\n";
            describe("ball, centre drop", result.ellipsoids[count / 2]);
            require(result.ellipsoids[count / 2].axes[0].w / result.ellipsoids[count / 2].axes[2].w < 1.3f,
                    "a drop inside a body of liquid is not near round");
        }
        // 32k drops of a spray, 3.5 radii apart: every one takes the wider
        // search (the pass's worst case).
        {
            std::vector<render::FluidParticle> spray;
            const float spacing = 3.5f * r;
            for (int x = 0; x < 32 && spray.size() < 32768; ++x)
                for (int y = 0; y < 32; ++y)
                    for (int z = 0; z < 32; ++z)
                        spray.push_back(drop(glm::vec3{x, y, z} * spacing, r, {0.0f, -3.0f, 0.0f}));
            const auto count = static_cast<uint32_t>(spray.size());
            const Result result =
                run(context, spray, {{.first = 0, .count = count, .radius = r, .shutter = shutter}}, 20);
            std::cout << "anisotropy pass for " << count << " spray drops: ";
            if (result.milliseconds >= 0.0)
                std::cout << result.milliseconds << " ms GPU (median of 20 back to back)\n";
            else
                std::cout << "no compute timestamps on this device\n";
        }
        std::cout << "fluid anisotropy checks passed\n";
    } catch (const std::exception &error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
