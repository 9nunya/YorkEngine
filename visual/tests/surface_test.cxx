#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <glm/gtc/quaternion.hpp>

#include "compute/context.hxx"
#include "compute/kernels.hxx"
#include "fluid/surface_layer.hxx"
#include "render/device.hxx"

// The surface liquid layer (fluid/surface_layer.hxx) on a headless device,
// fed by deposits (no solver), checked against what the physics says:
//   slope         a dam released at the top of a ramp runs down it and
//                 pools in the trough at its foot
//   merge         two pools spreading toward each other become one
//   conservation  liquid deposited over a long run, flowing over slopes,
//                 across levels and through re-centrings, is all still
//                 there (evaporation off) to 0.5 %
//   evaporation   a standing pool loses its material's rate times its area
//   pedestal      a pour onto a pedestal's top covers it as one connected
//                 pool (no rings or filaments), and what the top cannot
//                 hold spills over its edges as records
// and the layer's kernels are all in SurfaceLayer::kernels() (prewarmed:
// the first frame after a prewarm does not stall), plus its GPU time.
// Exits 77 (skipped) without a Vulkan device.
namespace {
    constexpr int kSkip = 77;
    using namespace york;
    using fluid::SurfaceLayer;

    void check(const bool condition, const std::string &message) {
        if (!condition)
            throw std::runtime_error(message);
    }

    std::string fmt(const double v, const int precision = 4) {
        std::ostringstream out;
        out << std::setprecision(precision) << v;
        return out.str();
    }

    fluid::SurfaceMaterial water() {
        fluid::SurfaceMaterial m;
        m.poolDepth = 0.002f;
        m.filmDepth = 0.0002f;
        m.viscosity = 1.0e-6f;
        return m;
    }

    fluid::Ground box(const glm::vec3 centre, const glm::vec3 half, const glm::quat rotation = glm::quat{1, 0, 0, 0}) {
        fluid::Ground g;
        g.shape = fluid::ColliderShape::Box;
        g.position = centre;
        g.extents = half;
        g.rotation = rotation;
        return g;
    }

    double total(const fluid::SurfaceReport &report) {
        return std::accumulate(report.volume.begin(), report.volume.end(), 0.0);
    }

    // Steps `frames` frames of 1/60 s; returns the last report.
    fluid::SurfaceReport run(SurfaceLayer &layer, fluid::SurfaceStep step, const int frames,
                             std::vector<fluid::SurfaceSpill> *spills = nullptr) {
        fluid::SurfaceReport last;
        for (int i = 0; i < frames; ++i) {
            layer.step(step);
            step.deposits = {};
            if (auto report = layer.takeReport()) {
                if (spills)
                    spills->insert(spills->end(), report->spills.begin(), report->spills.end());
                last = std::move(*report);
            }
        }
        return last;
    }

    // Wet cells of level 0 inside [lo, hi] (world x, z), and how many
    // 4-connected pieces they make.
    struct Coverage {
        int wet{0};
        int cells{0};
        int pieces{0};
    };
    Coverage coverage(SurfaceLayer &layer, const glm::vec2 lo, const glm::vec2 hi, const double minDepth = 1.0e-5) {
        const auto cells = layer.download(0);
        const SurfaceLayer::Placement &p = layer.placements()[0];
        const int n = static_cast<int>(p.size);
        Coverage out;
        std::vector<int> label(cells.size(), 0);
        const auto inside = [&](const int i, const int j) {
            const glm::vec2 c = p.origin + (glm::vec2{static_cast<float>(i), static_cast<float>(j)} + 0.5f) * p.cellSize;
            return c.x >= lo.x && c.x <= hi.x && c.y >= lo.y && c.y <= hi.y;
        };
        for (int j = 0; j < n; ++j)
            for (int i = 0; i < n; ++i)
                if (inside(i, j)) {
                    ++out.cells;
                    if (cells[j * n + i].depth > minDepth)
                        ++out.wet;
                }
        for (int j = 0; j < n; ++j)
            for (int i = 0; i < n; ++i) {
                if (!inside(i, j) || cells[j * n + i].depth <= minDepth || label[j * n + i] != 0)
                    continue;
                ++out.pieces;
                std::vector<std::pair<int, int>> stack{{i, j}};
                label[j * n + i] = out.pieces;
                while (!stack.empty()) {
                    const auto [x, y] = stack.back();
                    stack.pop_back();
                    const int dx[4]{1, -1, 0, 0}, dy[4]{0, 0, 1, -1};
                    for (int k = 0; k < 4; ++k) {
                        const int a = x + dx[k], b = y + dy[k];
                        if (a < 0 || b < 0 || a >= n || b >= n || !inside(a, b))
                            continue;
                        const int at = b * n + a;
                        if (label[at] == 0 && cells[at].depth > minDepth) {
                            label[at] = out.pieces;
                            stack.emplace_back(a, b);
                        }
                    }
                }
            }
        return out;
    }

    void testKernelsListed() {
        const auto listed = SurfaceLayer::kernels();
        std::set<std::string> names;
        for (const auto &spec : listed)
            names.emplace(spec.name);
        int registered = 0;
        for (const auto &meta : compute::kernelShaders()) {
            const std::string name{meta.name};
            if (name.rfind("surface/", 0) != 0)
                continue;
            ++registered;
            check(names.contains(name), name + " is not in SurfaceLayer::kernels() (it would not be prewarmed)");
        }
        check(registered == static_cast<int>(names.size()), "every SurfaceLayer kernel is registered for packing");
        std::cout << "  " << registered << " surface kernels listed for prewarm and packing\n";
    }

    // The first frame after a prewarm builds no kernel on the frame's thread.
    void testPrewarmed(render::Device &device) {
        compute::Context context{device};
        const auto specs = SurfaceLayer::kernels();
        context.prewarm(specs);
        SurfaceLayer layer{context};
        // Give the background builds time to finish (they would also be
        // waited for, not rebuilt, if a frame came sooner).
        std::this_thread::sleep_for(std::chrono::seconds(4));
        const fluid::SurfaceMaterial materials[]{water()};
        const fluid::Ground ground[]{box({0.0f, -0.5f, 0.0f}, {3.0f, 0.5f, 3.0f})};
        const fluid::SurfaceDeposit deposit{{0.0f, 0.0f, 0.0f}, 1.0e-5f, 0};
        fluid::SurfaceStep step;
        step.materials = materials;
        step.ground = ground;
        step.deposits = {&deposit, 1};
        const auto started = std::chrono::steady_clock::now();
        uint64_t frame = 0;
        context.submitAndWait([&](const vk::CommandBuffer commands) { frame = layer.record(commands, step); });
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        layer.retire(frame);
        std::cout << "  first frame after prewarm: " << fmt(ms, 3) << " ms (record + submit + wait)\n";
        check(ms < 50.0, "the layer's first frame stalls on kernel builds (" + fmt(ms) + " ms)");
    }

    void testSlope(compute::Context &context) {
        SurfaceLayer layer{context};
        // A ramp falling 0.3 m over 1 m along +x, then a trough between its
        // foot and a wall, on a floor.
        const float angle = std::atan2(0.3f, 1.0f);
        const glm::quat tilt = glm::angleAxis(-angle, glm::vec3{0.0f, 0.0f, 1.0f});
        const float half = 0.5f / std::cos(angle);
        const glm::vec3 top{0.5f, 0.15f, 0.0f};
        const fluid::Ground ground[]{
            box({0.0f, -0.5f, 0.0f}, {3.0f, 0.5f, 3.0f}),
            // The ramp: its top face runs from (0, 0.3) to (1, 0).
            box(top - tilt * glm::vec3{0.0f, 0.05f, 0.0f}, {half, 0.05f, 0.4f}, tilt),
            box({1.4f, 0.15f, 0.0f}, {0.05f, 0.15f, 0.6f}),
        };
        const fluid::SurfaceMaterial materials[]{water()};
        // The dam: 0.4 l across 6 cm at the top of the ramp.
        std::vector<fluid::SurfaceDeposit> dam;
        for (int i = 0; i < 3; ++i)
            for (int k = 0; k < 3; ++k) {
                const float x = 0.08f + 0.02f * static_cast<float>(i);
                const float z = -0.02f + 0.02f * static_cast<float>(k);
                dam.push_back({{x, 0.3f - 0.3f * x, z}, 0.4e-3f / 9.0f, 0});
            }
        fluid::SurfaceStep step;
        step.materials = materials;
        step.ground = ground;
        step.focus = {0.6f, 0.0f, 0.0f};
        step.deposits = dam;
        const auto report = run(layer, step, 720);
        // Where the liquid is: in the trough (past the ramp's foot) or on it.
        const auto cells = layer.download(0);
        const SurfaceLayer::Placement &p = layer.placements()[0];
        const int n = static_cast<int>(p.size);
        double trough = 0.0, ramp = 0.0, all = 0.0, rampDeepest = 0.0;
        double troughMin = 1e9, troughMax = -1e9;
        for (int j = 0; j < n; ++j)
            for (int i = 0; i < n; ++i) {
                const auto &cell = cells[j * n + i];
                if (cell.depth <= 0.0)
                    continue;
                const float x = p.origin.x + (static_cast<float>(i) + 0.5f) * p.cellSize;
                const double volume = cell.depth * p.cellSize * p.cellSize;
                all += volume;
                if (x > 1.0f && x < 1.35f) {
                    trough += volume;
                    // The pool (not the film its edges and the stream's
                    // trail leave).
                    if (cell.depth > 0.001) {
                        troughMin = std::min(troughMin, cell.bed + cell.depth);
                        troughMax = std::max(troughMax, cell.bed + cell.depth);
                    }
                } else if (x < 0.98f) {
                    ramp += volume;
                    rampDeepest = std::max(rampDeepest, cell.depth);
                }
            }
        std::cout << "  slope: " << fmt(all * 1e6) << " ml of " << fmt(0.4e3) << "; trough " << fmt(trough * 1e6)
                  << " ml, still on the ramp " << fmt(ramp * 1e6) << " ml (at most " << fmt(rampDeepest * 1e3)
                  << " mm deep: its wet trail); trough surface spread "
                  << fmt((troughMax - troughMin) * 1e3) << " mm\n";
        check(std::abs(total(report) - 0.4e-3) < 0.004 * 0.4e-3, "the dam's volume is kept");
        // All of it but the film a wetted surface keeps runs down.
        check(rampDeepest <= materials[0].filmDepth * 1.05, "nothing more than a film stays on the ramp");
        check(trough > 0.7 * all, "the dam runs down the ramp into the trough");
        check(troughMax - troughMin < 0.0015, "the pool in the trough lies level");
    }

    void testMerge(compute::Context &context) {
        SurfaceLayer layer{context};
        const fluid::Ground ground[]{box({0.0f, -0.5f, 0.0f}, {3.0f, 0.5f, 3.0f})};
        const fluid::SurfaceMaterial materials[]{water()};
        // Two pools of 0.25 l, 0.36 m apart: each spreads to ~0.125 m^2
        // (0.2 m across) at 2 mm, so their edges meet.
        const fluid::SurfaceDeposit pools[]{{{-0.18f, 0.0f, 0.0f}, 0.25e-3f, 0}, {{0.18f, 0.0f, 0.0f}, 0.25e-3f, 0}};
        fluid::SurfaceStep step;
        step.materials = materials;
        step.ground = ground;
        step.deposits = pools;
        run(layer, step, 2);
        step.deposits = {};
        const Coverage early = coverage(layer, {-1.0f, -1.0f}, {1.0f, 1.0f});
        run(layer, step, 300);
        const Coverage late = coverage(layer, {-1.0f, -1.0f}, {1.0f, 1.0f});
        std::cout << "  merge: " << early.pieces << " pools at first, " << late.pieces << " after 5 s ("
                  << late.wet << " wet cells)\n";
        check(early.pieces == 2, "two separate pools to start with");
        check(late.pieces == 1, "the two pools merge into one");
    }

    void testConservation(compute::Context &context) {
        SurfaceLayer layer{context};
        // Bumpy ground: a floor, a tilted slab and steps, liquid poured in
        // many places, some of them in the coarser levels; the focus moves
        // so the levels are re-centred and liquid crosses between them.
        const glm::quat tilt = glm::angleAxis(0.2f, glm::vec3{1.0f, 0.0f, 0.0f});
        const fluid::Ground ground[]{
            box({0.0f, -0.5f, 0.0f}, {40.0f, 0.5f, 40.0f}),
            box({1.0f, 0.05f, 1.0f}, {0.6f, 0.05f, 0.6f}, tilt),
            box({-2.0f, 0.04f, 0.5f}, {0.5f, 0.04f, 1.0f}),
            box({6.0f, 0.1f, -1.0f}, {1.0f, 0.1f, 1.0f}),
        };
        const fluid::SurfaceMaterial materials[]{water(), water()};
        fluid::SurfaceStep step;
        step.materials = materials;
        step.ground = ground;
        double poured = 0.0;
        uint32_t seed = 7;
        const auto next = [&seed] {
            seed = seed * 1664525u + 1013904223u;
            return static_cast<float>(seed >> 8) / static_cast<float>(1u << 24);
        };
        fluid::SurfaceReport report;
        // Liquid that ran over the steps' edges left as spill records.
        double spilled = 0.0;
        const auto take = [&] {
            if (auto r = layer.takeReport()) {
                for (const auto &s : r->spills)
                    spilled += static_cast<double>(s.units) * SurfaceLayer::kVolumeUnit;
                report = std::move(*r);
            }
        };
        for (int frame = 0; frame < 1500; ++frame) {
            std::vector<fluid::SurfaceDeposit> deposits;
            if (frame < 900)
                for (int k = 0; k < 12; ++k) {
                    const glm::vec3 at{next() * 12.0f - 4.0f, 0.3f, next() * 6.0f - 3.0f};
                    const float volume = 2.0e-6f + next() * 1.0e-5f;
                    deposits.push_back({at, volume, static_cast<uint32_t>(k & 1)});
                    poured += volume;
                }
            step.deposits = deposits;
            // The focus walks 8 m out along x and back.
            const float t = static_cast<float>(frame) / 1500.0f;
            step.focus = {8.0f * std::sin(t * 3.14159f), 0.0f, 0.5f * t};
            layer.step(step);
            take();
        }
        step.deposits = {};
        for (int frame = 0; frame < 30; ++frame) {
            layer.step(step);
            take();
        }
        // Every unit is rounded stochastically on its way in: the
        // expectation is exact, a few units per deposit either way.
        const double held = total(report);
        const double error = std::abs(held + spilled + report.lost - poured) / poured;
        std::cout << "  conservation: poured " << fmt(poured * 1e3, 6) << " l, held " << fmt(held * 1e3, 6)
                  << " l, spilled " << fmt(spilled * 1e3, 6) << " l, lost " << fmt(report.lost * 1e6) << " ml, error " << fmt(error * 100.0, 3) << " %\n";
        check(report.lost == 0.0, "nothing deposited outside the levels");
        check(error < 0.005, "the layer conserves volume over a long run");
    }

    void testEvaporation(compute::Context &context) {
        SurfaceLayer layer{context};
        const fluid::Ground ground[]{box({0.0f, -0.5f, 0.0f}, {3.0f, 0.5f, 3.0f})};
        fluid::SurfaceMaterial m = water();
        const fluid::SurfaceMaterial still[]{m};
        // A 0.3 l pool, left to settle without evaporating.
        const fluid::SurfaceDeposit pool{{0.0f, 0.0f, 0.0f}, 0.3e-3f, 0};
        fluid::SurfaceStep step;
        step.materials = still;
        step.ground = ground;
        step.deposits = {&pool, 1};
        run(layer, step, 240);
        step.deposits = {};
        const Coverage before = coverage(layer, {-2.0f, -2.0f}, {2.0f, 2.0f});
        // Now 20 um/s for 10 s: 0.2 mm off a ~2 mm pool, its area unchanged.
        m.evaporation = 2.0e-5f;
        const fluid::SurfaceMaterial drying[]{m};
        step.materials = drying;
        const double evaporatedBefore = layer.evaporatedTotal()[0];
        const fluid::SurfaceReport report = run(layer, step, 600);
        // The last report answers the last frame (step() waits): 600 frames.
        const double evaporated = layer.evaporatedTotal()[0] - evaporatedBefore;
        const Coverage after = coverage(layer, {-2.0f, -2.0f}, {2.0f, 2.0f});
        const double area = 0.5 * (before.wet + after.wet) * 0.02 * 0.02;
        const double expected = 2.0e-5 * area * 10.0;
        std::cout << "  evaporation: " << fmt(evaporated * 1e6) << " ml off " << fmt(area * 1e4) << " cm^2 in 10 s, "
                  << fmt(expected * 1e6) << " ml expected (" << before.wet << " -> " << after.wet
                  << " wet cells), " << fmt(total(report) * 1e6) << " ml left\n";
        check(std::abs(evaporated - expected) < 0.03 * expected, "the pool evaporates at its configured rate");
        check(std::abs(total(report) + evaporated - 0.3e-3) < 0.002 * 0.3e-3, "what evaporated is what left");
    }

    void testPedestal(compute::Context &context) {
        SurfaceLayer layer{context};
        // The showcase's pedestal: 0.8 m square, its top 1 m up, on a floor;
        // 2.5 l poured onto the middle of its top over 6.3 s (more than its
        // top holds at a ledge's pinning depth: the rest spills).
        const fluid::Ground ground[]{
            box({0.0f, -0.5f, 0.0f}, {3.0f, 0.5f, 3.0f}),
            box({0.0f, 0.5f, 0.0f}, {0.4f, 0.5f, 0.4f}),
        };
        const fluid::SurfaceMaterial materials[]{water()};
        fluid::SurfaceStep step;
        step.materials = materials;
        step.ground = ground;
        std::vector<fluid::SurfaceSpill> spills;
        fluid::SurfaceReport report;
        uint32_t seed = 99;
        const auto next = [&seed] {
            seed = seed * 1664525u + 1013904223u;
            return static_cast<float>(seed >> 8) / static_cast<float>(1u << 24) - 0.5f;
        };
        const int pourFrames = 378;
        const float perFrame = 2.5e-3f / static_cast<float>(pourFrames);
        for (int frame = 0; frame < pourFrames + 840; ++frame) {
            std::vector<fluid::SurfaceDeposit> landing;
            if (frame < pourFrames)
                for (int k = 0; k < 6; ++k)
                    landing.push_back({{next() * 0.06f, 1.0f, next() * 0.06f}, perFrame / 6.0f, 0});
            step.deposits = landing;
            layer.step(step);
            if (auto r = layer.takeReport()) {
                spills.insert(spills.end(), r->spills.begin(), r->spills.end());
                report = std::move(*r);
            }
        }
        const Coverage top = coverage(layer, {-0.39f, -0.39f}, {0.39f, 0.39f});
        double spilled = 0.0;
        int offTop = 0;
        for (const auto &s : spills) {
            spilled += static_cast<double>(s.units) * SurfaceLayer::kVolumeUnit;
            offTop += std::max(std::abs(s.position.x), std::abs(s.position.z)) >= 0.39f ? 1 : 0;
        }
        const double held = total(report);
        std::cout << "  pedestal: " << top.wet << " of " << top.cells << " top cells wet ("
                  << fmt(100.0 * top.wet / std::max(top.cells, 1)) << " %) in " << top.pieces << " piece(s); "
                  << fmt(spilled * 1e3) << " l spilled in " << spills.size() << " records (" << offTop
                  << " at the edge), " << fmt(held * 1e3) << " l on top\n";
        check(top.pieces == 1, "the pour lies on the pedestal as one connected pool");
        check(top.wet >= 0.97 * top.cells, "the pool covers the pedestal's top");
        check(spilled > 0.0 && offTop == static_cast<int>(spills.size()), "what the top cannot hold spills at its edges");
        check(std::abs(held + spilled - 2.5e-3) < 0.005 * 2.5e-3, "the pour's volume is the pool plus the spill");
    }

    // GPU ms per frame and the phases, of the newest retired frame.
    double gpuTime(SurfaceLayer &layer, std::string &phases) {
        double gpu = 0.0;
        for (const auto &[label, ms] : layer.timings()) {
            gpu += ms;
            phases += " " + label + " " + fmt(ms, 3);
        }
        return gpu;
    }

    void testPerformance(compute::Context &context) {
        {
            // A blood pool's worth on a floor.
            SurfaceLayer layer{context};
            const fluid::Ground ground[]{box({0.0f, -0.5f, 0.0f}, {40.0f, 0.5f, 40.0f})};
            const fluid::SurfaceMaterial materials[]{water()};
            const fluid::SurfaceDeposit pool{{0.3f, 0.0f, 0.2f}, 0.5e-3f, 0};
            fluid::SurfaceStep step;
            step.materials = materials;
            step.ground = ground;
            step.deposits = {&pool, 1};
            run(layer, step, 120);
            std::string phases;
            const double gpu = gpuTime(layer, phases);
            std::cout << "  performance: a 0.5 l pool, GPU " << fmt(gpu, 3) << " ms/frame (" << phases << " )\n";
        }
        SurfaceLayer layer{context};
        const fluid::Ground ground[]{box({0.0f, -0.5f, 0.0f}, {40.0f, 0.5f, 40.0f})};
        const fluid::SurfaceMaterial materials[]{water()};
        std::vector<fluid::SurfaceDeposit> spread;
        // 30 litres in a grid over 6 x 6 m: a large wet area in every level.
        for (int i = 0; i < 30; ++i)
            for (int k = 0; k < 30; ++k)
                spread.push_back({{-3.0f + 0.2f * i, 0.0f, -3.0f + 0.2f * k}, 3.0e-2f / 900.0f, 0});
        fluid::SurfaceStep step;
        step.materials = materials;
        step.ground = ground;
        step.deposits = spread;
        run(layer, step, 120);
        std::string phases;
        const double gpu = gpuTime(layer, phases);
        const auto cells = layer.download(0);
        const auto wet = std::count_if(cells.begin(), cells.end(), [](const auto &c) { return c.depth > 0.0; });
        std::cout << "  performance: " << wet << " wet level-0 cells (30 l over 6 x 6 m), GPU " << fmt(gpu, 3) << " ms/frame (" << phases
                  << " )\n";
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
        const auto started = std::chrono::steady_clock::now();
        testKernelsListed();
        testPrewarmed(*device);
        compute::Context context{*device};
        testSlope(context);
        testMerge(context);
        testEvaporation(context);
        testPedestal(context);
        testConservation(context);
        testPerformance(context);
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        std::cout << "surface tests passed in " << fmt(seconds, 3) << " s\n";
    } catch (const std::exception &error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
