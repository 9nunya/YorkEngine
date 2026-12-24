#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <numbers>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "compute/context.hxx"
#include "fluid/liquid_world.hxx"
#include "fluid/mpm_solver.hxx"
#include "render/device.hxx"

// The MLS-MPM liquid solver on a headless device (no window): determinism,
// a dam break, viscosity, drop merging, a yield-stress gel, colliders with
// impacts and reaction impulses, compaction, and GPU time for 32k
// particles. Exits 77 (skipped) when the machine has no Vulkan device.
namespace {
    constexpr int kSkip = 77;
    using namespace york;
    using fluid::MpmSolver;

    void check(const bool condition, const std::string &message) {
        if (!condition)
            throw std::runtime_error(message);
    }

    std::string fmt(const double v, const int precision = 4) {
        std::ostringstream out;
        out << std::fixed << std::setprecision(precision) << v;
        return out.str();
    }

    struct Particle {
        glm::vec3 position;
        float mass;
    };

    std::vector<Particle> download(compute::Context &context, const MpmSolver &solver, const uint32_t count) {
        std::vector<Particle> out(count);
        if (count == 0)
            return out;
        compute::Buffer staging{context.device(), count * sizeof(glm::vec4), compute::Memory::Readback};
        context.submitAndWait([&](const vk::CommandBuffer commands) {
            context.copy(commands, solver.positions(), staging, count * sizeof(glm::vec4));
        });
        std::memcpy(out.data(), staging.mapped(), count * sizeof(glm::vec4));
        return out;
    }

    // Particles on a lattice of the solver's spacing filling [min, max).
    std::vector<fluid::EmitParticle> block(const MpmSolver &solver, const glm::vec3 min, const glm::vec3 max,
                                           const uint32_t material, const glm::vec3 velocity = glm::vec3{0.0f}) {
        std::vector<fluid::EmitParticle> out;
        const float s = solver.particleSpacing();
        for (float z = min.z + 0.5f * s; z < max.z; z += s)
            for (float y = min.y + 0.5f * s; y < max.y; y += s)
                for (float x = min.x + 0.5f * s; x < max.x; x += s)
                    out.push_back(fluid::EmitParticle{glm::vec3{x, y, z}, material, velocity, 0.0f});
        return out;
    }

    std::vector<fluid::EmitParticle> sphere(const MpmSolver &solver, const glm::vec3 centre, const float radius,
                                            const uint32_t material, const glm::vec3 velocity) {
        std::vector<fluid::EmitParticle> out;
        const float s = solver.particleSpacing();
        const int n = static_cast<int>(std::ceil(radius / s));
        for (int k = -n; k <= n; ++k)
            for (int j = -n; j <= n; ++j)
                for (int i = -n; i <= n; ++i) {
                    const glm::vec3 offset = glm::vec3{i, j, k} * s;
                    if (glm::length(offset) <= radius)
                        out.push_back(fluid::EmitParticle{centre + offset, material, velocity, 0.0f});
                }
        return out;
    }

    fluid::StepParams boxed(const glm::vec3 min, const glm::vec3 max) {
        fluid::StepParams params;
        params.domainMin = min;
        params.domainMax = max;
        params.container.enabled = true;
        params.container.min = min;
        params.container.max = max;
        return params;
    }

    fluid::Report run(MpmSolver &solver, const fluid::StepParams &params, const int frames) {
        std::optional<fluid::Report> last;
        for (int f = 0; f < frames; ++f) {
            solver.step(params);
            if (auto report = solver.takeReport())
                last = std::move(report);
        }
        check(last.has_value(), "a report came back");
        check(last->lostBlocks == 0, "the grid lost blocks (" + std::to_string(last->lostBlocks) + ")");
        check(!last->massOverflow, "a grid node's mass overflowed");
        return *last;
    }

    bool finite(const std::vector<Particle> &particles) {
        return std::ranges::all_of(particles, [](const Particle &p) {
            return std::isfinite(p.position.x) && std::isfinite(p.position.y) && std::isfinite(p.position.z);
        });
    }

    glm::vec3 centreOfMass(const std::vector<Particle> &particles) {
        glm::vec3 sum{0.0f};
        for (const Particle &p : particles) sum += p.position;
        return sum / static_cast<float>(std::max<std::size_t>(particles.size(), 1));
    }

    // Connected components with particles linked closer than `link`.
    std::vector<std::size_t> components(const std::vector<Particle> &particles, const float link) {
        std::vector<std::size_t> parent(particles.size());
        std::iota(parent.begin(), parent.end(), 0);
        auto find = [&](std::size_t i) {
            while (parent[i] != i) i = parent[i] = parent[parent[i]];
            return i;
        };
        std::map<std::array<int, 3>, std::vector<std::size_t>> cells;
        auto cellOf = [&](const glm::vec3 p) {
            return std::array<int, 3>{static_cast<int>(std::floor(p.x / link)), static_cast<int>(std::floor(p.y / link)),
                                      static_cast<int>(std::floor(p.z / link))};
        };
        for (std::size_t i = 0; i < particles.size(); ++i) cells[cellOf(particles[i].position)].push_back(i);
        for (std::size_t i = 0; i < particles.size(); ++i) {
            const auto c = cellOf(particles[i].position);
            for (int dz = -1; dz <= 1; ++dz)
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx) {
                        const auto found = cells.find({c[0] + dx, c[1] + dy, c[2] + dz});
                        if (found == cells.end()) continue;
                        for (const std::size_t j : found->second)
                            if (j > i && glm::length(particles[i].position - particles[j].position) < link)
                                parent[find(i)] = find(j);
                    }
        }
        std::map<std::size_t, std::size_t> sizes;
        for (std::size_t i = 0; i < particles.size(); ++i) ++sizes[find(i)];
        std::vector<std::size_t> out;
        for (const auto &[root, size] : sizes) out.push_back(size);
        std::ranges::sort(out, std::greater{});
        return out;
    }

    // Square roots of the covariance's eigenvalues (Jacobi), largest first.
    std::array<float, 3> principalSpreads(const std::vector<Particle> &particles) {
        const glm::vec3 c = centreOfMass(particles);
        double a[3][3]{};
        for (const Particle &p : particles) {
            const glm::vec3 d = p.position - c;
            for (int r = 0; r < 3; ++r)
                for (int k = 0; k < 3; ++k) a[r][k] += static_cast<double>(d[r]) * d[k];
        }
        for (auto &row : a)
            for (double &v : row) v /= static_cast<double>(particles.size());
        for (int sweep = 0; sweep < 50; ++sweep)
            for (int p = 0; p < 2; ++p)
                for (int q = p + 1; q < 3; ++q) {
                    if (std::abs(a[p][q]) < 1e-30) continue;
                    const double theta = 0.5 * std::atan2(2.0 * a[p][q], a[q][q] - a[p][p]);
                    const double cs = std::cos(theta), sn = std::sin(theta);
                    for (int k = 0; k < 3; ++k) {
                        const double akp = a[k][p], akq = a[k][q];
                        a[k][p] = cs * akp - sn * akq;
                        a[k][q] = sn * akp + cs * akq;
                    }
                    for (int k = 0; k < 3; ++k) {
                        const double apk = a[p][k], aqk = a[q][k];
                        a[p][k] = cs * apk - sn * aqk;
                        a[q][k] = sn * apk + cs * aqk;
                    }
                }
        std::array<float, 3> out{static_cast<float>(std::sqrt(std::max(a[0][0], 0.0))),
                                 static_cast<float>(std::sqrt(std::max(a[1][1], 0.0))),
                                 static_cast<float>(std::sqrt(std::max(a[2][2], 0.0)))};
        std::ranges::sort(out, std::greater{});
        return out;
    }

    float percentileY(const std::vector<Particle> &particles, const float fraction) {
        std::vector<float> ys;
        for (const Particle &p : particles) ys.push_back(p.position.y);
        std::ranges::sort(ys);
        return ys[std::min(ys.size() - 1, static_cast<std::size_t>(fraction * static_cast<float>(ys.size())))];
    }

    // ---- tests --------------------------------------------------------------

    void testCompaction(compute::Context &context) {
        MpmSolver solver{context};
        const uint32_t water = solver.addMaterial(fluid::Material::water());
        auto keep = block(solver, {0.0f, 0.0f, 0.0f}, {0.06f, 0.06f, 0.06f}, water);
        auto brief = block(solver, {0.1f, 0.0f, 0.0f}, {0.16f, 0.06f, 0.06f}, water);
        for (auto &p : brief) p.lifetime = 0.05f;
        solver.emit(keep);
        solver.emit(brief);
        fluid::StepParams params = boxed({-0.05f, -0.01f, -0.05f}, {0.25f, 0.2f, 0.1f});
        auto report = run(solver, params, 1);
        check(report.particles == keep.size() + brief.size(), "every emitted particle is live");
        report = run(solver, params, 5);
        check(report.particles == keep.size(), "aged-out particles are removed (" + std::to_string(report.particles) + ")");
        solver.removeOutside({-1.0f, -1.0f, -1.0f}, {0.03f, 1.0f, 1.0f});
        report = run(solver, params, 1);
        const auto left = download(context, solver, report.particles);
        check(report.particles > 0 && report.particles < keep.size(), "removeOutside removes some");
        check(std::ranges::all_of(left, [](const Particle &p) { return p.position.x <= 0.03f + 0.02f; }),
              "removeOutside keeps the ones inside");
        check(report.materials[water].count == report.particles && report.materials[water].first == 0,
              "the material run covers every particle");
        // The bounds cover every live particle, and nothing outside the box.
        glm::vec3 lo{1.0e9f}, hi{-1.0e9f};
        for (const Particle &p : left) {
            lo = glm::min(lo, p.position);
            hi = glm::max(hi, p.position);
        }
        check(report.hasBounds && report.boundsMin == lo && report.boundsMax == hi,
              "the report's bounds are the live particles' exact bounds");
        // Removal by material: the other liquid stays, and what is emitted
        // with the removal survives it.
        const uint32_t honey = solver.addMaterial(fluid::Material::honey());
        solver.emit(block(solver, {0.15f, 0.0f, 0.0f}, {0.2f, 0.04f, 0.04f}, honey));
        report = run(solver, params, 1);
        const uint32_t honeyCount = report.materials[honey].count;
        const uint32_t waterCount = report.materials[water].count;
        check(honeyCount > 0 && waterCount > 0, "two liquids live");
        solver.removeMaterials(1u << water);
        auto again = block(solver, {0.0f, 0.1f, 0.0f}, {0.03f, 0.13f, 0.03f}, water);
        solver.emit(again);
        report = run(solver, params, 1);
        check(report.materials[honey].count == honeyCount, "removing water keeps the honey");
        check(report.materials[water].count == again.size(), "only the water emitted with the removal is left");
        std::cout << "compaction: " << keep.size() + brief.size() << " -> " << keep.size() << " (aged out) -> "
                  << left.size() << " (removeOutside); removeMaterials " << waterCount << " -> "
                  << report.materials[water].count << " water, honey kept\n";
    }

    std::vector<Particle> determinismRun(compute::Context &context) {
        MpmSolver solver{context};
        const uint32_t water = solver.addMaterial(fluid::Material::water());
        solver.emit(block(solver, {0.0f, 0.0f, 0.0f}, {0.1f, 0.15f, 0.08f}, water));
        fluid::StepParams params = boxed({0.0f, 0.0f, 0.0f}, {0.3f, 0.3f, 0.08f});
        const fluid::Collider ball{.shape = fluid::ColliderShape::Sphere, .position = {0.2f, 0.03f, 0.04f},
                                   .extents = glm::vec3{0.04f}};
        params.colliders = std::span{&ball, 1};
        const auto report = run(solver, params, 60);
        return download(context, solver, report.particles);
    }

    void testDeterminism(compute::Context &context) {
        const auto a = determinismRun(context);
        const auto b = determinismRun(context);
        check(a.size() == b.size() && !a.empty(), "both runs keep the same particles");
        check(std::memcmp(a.data(), b.data(), a.size() * sizeof(Particle)) == 0, "60 steps are not bit-identical");
        std::cout << "determinism: " << a.size() << " particles, 60 steps, bit-identical\n";
    }

    void testDamBreak(compute::Context &context) {
        MpmSolver solver{context};
        const uint32_t water = solver.addMaterial(fluid::Material::water());
        const glm::vec3 boxMin{0.0f}, boxMax{0.5f, 0.4f, 0.15f};
        const auto emitted = block(solver, boxMin, {0.15f, 0.3f, 0.15f}, water);
        solver.emit(emitted);
        fluid::StepParams params = boxed(boxMin, boxMax);
        auto report = run(solver, params, 1);
        const auto start = download(context, solver, report.particles);
        float startMaxX = 0.0f;
        for (const Particle &p : start) startMaxX = std::max(startMaxX, p.position.x);
        uint32_t substeps = 0;
        for (int f = 1; f < 120; ++f) {
            report = run(solver, params, 1);
            substeps += report.substeps;
        }
        const auto end = download(context, solver, report.particles);
        check(report.particles == emitted.size(), "dam break lost particles");
        check(finite(end), "dam break has NaN/inf");
        float maxX = 0.0f;
        bool inside = true;
        for (const Particle &p : end) {
            maxX = std::max(maxX, p.position.x);
            inside = inside && glm::all(glm::greaterThanEqual(p.position, boxMin - 1e-5f)) &&
                     glm::all(glm::lessThanEqual(p.position, boxMax + 1e-5f));
        }
        const float dropped = centreOfMass(start).y - centreOfMass(end).y;
        std::cout << "dam break: " << end.size() << " particles, 2 s, " << substeps << " substeps; max x "
                  << fmt(startMaxX) << " -> " << fmt(maxX) << " m, centre of mass dropped " << fmt(dropped)
                  << " m, max speed " << fmt(report.maxSpeed, 2) << " m/s\n";
        check(inside, "a particle left the box");
        check(maxX - startMaxX > 0.5f * (boxMax.x - boxMin.x), "the column did not spread");
        check(dropped > 0.02f, "the centre of mass did not drop");
    }

    // A 5 cm cube released against the end wall of a 1 m long channel: how
    // far its front runs in `seconds`. (A real 10 Pa*s honey block of 10 cm
    // runs ~16 cm in 0.5 s by Huppert's viscous gravity current; a 5 cm
    // one ~6 cm, while water reaches the far wall either way.)
    float frontTravel(compute::Context &context, const fluid::Material &material, const float seconds) {
        MpmSolver::Settings settings;
        settings.cellSize = 0.01f;
        MpmSolver solver{context, settings};
        const uint32_t id = solver.addMaterial(material);
        constexpr float size = 0.05f;
        solver.emit(block(solver, {0.0f, 0.0f, 0.0f}, glm::vec3{size}, id));
        fluid::StepParams params = boxed({0.0f, 0.0f, 0.0f}, {1.0f, 0.2f, size});
        const auto report = run(solver, params, static_cast<int>(std::lround(seconds * 60.0f)));
        float maxX = 0.0f;
        for (const Particle &p : download(context, solver, report.particles)) maxX = std::max(maxX, p.position.x);
        return maxX - size;
    }

    void testViscosity(compute::Context &context) {
        constexpr float seconds = 0.5f;
        const float water = frontTravel(context, fluid::Material::water(), seconds);
        const float honey = frontTravel(context, fluid::Material::honey(), seconds);
        std::cout << "viscosity: front after " << seconds << " s: water " << fmt(water) << " m, honey " << fmt(honey)
                  << " m (ratio " << fmt(honey / water, 3) << ")\n";
        check(water > 0.2f, "water did not run out");
        check(honey <= water / 10.0f, "honey ran more than a tenth as far as water");
    }

    void testDrops(compute::Context &context) {
        MpmSolver::Settings settings;
        settings.cellSize = 0.003f;
        settings.capacity = 8192;
        MpmSolver solver{context, settings};
        const uint32_t water = solver.addMaterial(fluid::Material::water());
        constexpr float radius = 0.01f, gap = 0.005f;
        const float offset = radius + 0.5f * gap;
        solver.emit(sphere(solver, {-offset, 0.0f, 0.0f}, radius, water, {0.05f, 0.0f, 0.0f}));
        solver.emit(sphere(solver, {offset, 0.0f, 0.0f}, radius, water, {-0.05f, 0.0f, 0.0f}));
        fluid::StepParams params;
        params.dt = 1.0f / 120.0f;
        params.gravity = glm::vec3{0.0f};
        params.domainMin = glm::vec3{-0.05f};
        params.domainMax = glm::vec3{0.05f};
        const float link = 1.5f * settings.cellSize;
        auto report = run(solver, params, 1);
        const auto before = components(download(context, solver, report.particles), link);
        check(before.size() == 2, "the drops start apart (" + std::to_string(before.size()) + " components)");
        report = run(solver, params, 119);
        const auto end = download(context, solver, report.particles);
        const auto after = components(end, link);
        const auto spread = principalSpreads(end);
        std::cout << "drops: " << end.size() << " particles, components " << before.size() << " -> " << after.size()
                  << " (largest " << after.front() << "), principal spreads " << fmt(spread[0] * 1000, 2) << "/"
                  << fmt(spread[1] * 1000, 2) << "/" << fmt(spread[2] * 1000, 2) << " mm, ratio "
                  << fmt(spread[0] / spread[2], 3) << "\n";
        check(finite(end), "drops have NaN/inf");
        check(after.size() == 1, "the drops did not end as one cluster");
        check(spread[0] / spread[2] < 1.5f, "the merged drop is not roughly spherical");
    }

    void testHoneyJetDoesNotSplay(compute::Context &context) {
        MpmSolver::Settings settings;
        settings.cellSize = 0.015f;
        MpmSolver solver{context, settings};
        const uint32_t honey = solver.addMaterial(fluid::Material::honey());
        const auto params = boxed({-0.30f, 0.0f, -0.30f}, {0.30f, 1.2f, 0.30f});
        constexpr float speed = 0.3f, radius = 0.011f;
        const float spacing = solver.particleSpacing();
        double nextLayer = 0.0;
        fluid::Report report{};
        std::size_t emitted = 0;
        double sumRadiusSquared = 0.0;
        std::size_t samples = 0;
        for (int frame = 0; frame < 66; ++frame) {
            const double t = frame * static_cast<double>(params.dt);
            const double end = t + params.dt;
            std::vector<fluid::EmitParticle> fresh;
            while (nextLayer < end) {
                const float y = 1.0f - speed * static_cast<float>(end - nextLayer);
                for (int dz = -1; dz <= 1; ++dz)
                    for (int dx = -1; dx <= 1; ++dx) {
                        const float x = dx * spacing, z = dz * spacing;
                        if (x * x + z * z <= radius * radius)
                            fresh.push_back({glm::vec3{x, y, z}, honey, {0.0f, -speed, 0.0f}, 0.0f});
                    }
                nextLayer += spacing / speed;
            }
            emitted += fresh.size();
            if (!fresh.empty()) solver.emit(fresh);
            report = run(solver, params, 1);
            if (frame < 30 || frame % 3 != 0) continue;
            const auto particles = download(context, solver, report.particles);
            check(finite(particles), "honey jet has NaN/inf");
            for (const auto &p : particles) {
                if (p.position.y < 0.20f || p.position.y > 0.55f) continue;
                sumRadiusSquared += p.position.x * p.position.x + p.position.z * p.position.z;
                ++samples;
            }
        }
        check(report.particles == emitted, "honey jet lost particles in the closed container");
        check(samples >= 180, "honey jet had too few samples in the falling band");
        const double lateralRms = std::sqrt(sumRadiusSquared / samples);
        std::cout << "honey jet: " << samples << " samples, lateral RMS "
                  << fmt(lateralRms * 1000, 2) << " mm, " << report.particles << " particles retained\n";
        check(lateralRms < 0.018, "honey jet splayed to more than 18 mm RMS");
    }

    float settledHeight(compute::Context &context, const fluid::Material &material) {
        MpmSolver::Settings settings;
        settings.cellSize = 0.01f;
        MpmSolver solver{context, settings};
        const uint32_t id = solver.addMaterial(material);
        solver.emit(block(solver, {-0.03f, 0.02f, -0.03f}, {0.03f, 0.08f, 0.03f}, id));
        const fluid::StepParams params = boxed({-0.25f, 0.0f, -0.25f}, {0.25f, 0.3f, 0.25f});
        const auto report = run(solver, params, 90);
        const auto end = download(context, solver, report.particles);
        check(finite(end), "settling cube has NaN/inf");
        return percentileY(end, 0.98f);
    }

    void testGelatin(compute::Context &context) {
        constexpr float height = 0.06f;
        const float gel = settledHeight(context, fluid::Material::gelatin());
        const float water = settledHeight(context, fluid::Material::water());
        std::cout << "gelatin: a " << height * 100 << " cm cube after 1.5 s stands " << fmt(gel * 100, 2) << " cm ("
                  << fmt(gel / height * 100, 1) << "%), water " << fmt(water * 100, 2) << " cm ("
                  << fmt(water / height * 100, 1) << "%)\n";
        check(gel >= 0.6f * height, "gelatin did not hold its shape");
        check(water < 0.5f * height, "water did not flatten");
    }

    void testHighGelatinDrop(compute::Context &context) {
        MpmSolver::Settings settings;
        settings.cellSize = 0.015f;
        MpmSolver solver{context, settings};
        const uint32_t material = solver.addMaterial(fluid::Material::gelatin());
        constexpr float edge = 0.135f, bottom = 0.7f;
        const glm::vec3 centre{0.0f, bottom + edge / 2.0f, 0.0f};
        auto gel = block(solver, centre - glm::vec3(edge / 2.0f), centre + glm::vec3(edge / 2.0f), material);
        for (auto &particle : gel)
            particle.velocity = glm::cross(glm::vec3{2.0f, 3.0f, 1.0f}, particle.position - centre);
        solver.emit(gel);
        auto params = boxed({-0.55f, 0.0f, -0.55f}, {0.55f, 1.1f, 0.55f});
        // The 17.5 ms cadence from the stability diagnosis. The first physical
        // impact happens during the first half-second; samples cover rebound
        // and later settling, not just the immediate optimistic frame.
        params.dt = 0.0175f;
        const auto impact = run(solver, params, 25);
        const auto early = download(context, solver, impact.particles);
        const auto mid = run(solver, params, 96);
        const auto middle = download(context, solver, mid.particles);
        const auto report = run(solver, params, 84);
        const auto late = download(context, solver, report.particles);
        check(finite(early) && finite(middle) && finite(late), "high drop produced nonfinite gelatin");
        check(early.size() == gel.size() && middle.size() == gel.size() && late.size() == gel.size(),
              "high drop lost gelatin in the closed box");
        const auto groups = components(late, solver.particleSpacing() * 1.8f);
        const float earlyHeight = percentileY(early, 0.98f);
        const float middleHeight = percentileY(middle, 0.98f);
        const float lateHeight = percentileY(late, 0.98f);
        std::cout << "high gelatin: particles " << gel.size() << ", components " << groups.size()
                  << ", largest " << groups.front() << ", height mm " << earlyHeight * 1000.0f
                  << "/" << middleHeight * 1000.0f << "/" << lateHeight * 1000.0f
                  << ", final substeps " << report.substeps << '\n';
        check(groups.front() * 100 >= gel.size() * 99, "high drop fragmented most of the gelatin");
        check(lateHeight >= edge * 0.68f && lateHeight <= edge * 1.25f,
              "after impact gelatin failed to recover and settle near its original height");
    }

    void testColliders(compute::Context &context) {
        // A stream onto a static sphere and the floor.
        {
            MpmSolver solver{context};
            const uint32_t water = solver.addMaterial(fluid::Material::water());
            fluid::StepParams params = boxed({-0.2f, 0.0f, -0.2f}, {0.2f, 0.5f, 0.2f});
            const fluid::Collider ball{.shape = fluid::ColliderShape::Sphere, .position = {0.0f, 0.15f, 0.0f},
                                       .extents = glm::vec3{0.05f}};
            params.colliders = std::span{&ball, 1};
            float minDistance = 1.0f;
            std::size_t impacts = 0, onBall = 0, onFloor = 0;
            float slowest = 1e9f, fastest = 0.0f;
            for (int f = 0; f < 90; ++f) {
                if (f < 60) {
                    std::vector<fluid::EmitParticle> nozzle;
                    const float s = solver.particleSpacing();
                    for (float z = -0.015f; z <= 0.015f; z += s)
                        for (float x = -0.015f; x <= 0.015f; x += s)
                            if (x * x + z * z <= 0.015f * 0.015f)
                                nozzle.push_back({{x + 0.02f, 0.42f, z}, water, {0.0f, -1.0f, 0.0f}, 0.0f});
                    solver.emit(nozzle);
                }
                const auto report = run(solver, params, 1);
                for (const fluid::Impact &impact : report.impacts) {
                    ++impacts;
                    slowest = std::min(slowest, impact.speed);
                    fastest = std::max(fastest, impact.speed);
                    (impact.collider == 0 ? onBall : onFloor) += 1;
                }
                for (const Particle &p : download(context, solver, report.particles))
                    minDistance = std::min(minDistance, glm::length(p.position - ball.position) - ball.extents.x);
            }
            std::cout << "colliders: closest particle to the sphere " << fmt(minDistance * 1000, 3) << " mm outside; "
                      << impacts << " impacts (" << onBall << " sphere, " << onFloor << " walls), speeds "
                      << fmt(slowest, 2) << ".." << fmt(fastest, 2) << " m/s\n";
            check(minDistance >= -1.0e-5f, "a particle ended up inside the sphere");
            check(impacts > 0, "no impacts reported");
            // Free fall from 0.42 m at 1 m/s lands at about 3.0 m/s.
            check(slowest >= 1.0f && fastest <= 3.6f, "implausible impact speeds");
        }
        // Liquid resting on a box collider: the box carries its weight.
        {
            MpmSolver solver{context};
            const uint32_t water = solver.addMaterial(fluid::Material::water());
            fluid::StepParams params = boxed({-0.1f, -0.1f, -0.1f}, {0.1f, 0.3f, 0.1f});
            const fluid::Collider slab{.shape = fluid::ColliderShape::Box, .position = {0.0f, -0.05f, 0.0f},
                                       .extents = {0.2f, 0.05f, 0.2f}};
            params.colliders = std::span{&slab, 1};
            const auto emitted = block(solver, {-0.1f, 0.0f, -0.1f}, {0.1f, 0.04f, 0.1f}, water);
            solver.emit(emitted);
            fluid::Report report = run(solver, params, 60);
            glm::vec3 impulse{0.0f};
            float mass = 0.0f;
            for (int f = 0; f < 30; ++f) {
                report = run(solver, params, 1);
                check(report.colliderImpulses.size() == 1, "one impulse per collider");
                impulse += report.colliderImpulses[0].linear;
            }
            for (const Particle &p : download(context, solver, report.particles)) mass += p.mass;
            const float expected = mass * 9.81f * 30.0f * params.dt;
            std::cout << "colliders: box under " << fmt(mass, 3) << " kg of water: impulse over 0.5 s ("
                      << fmt(impulse.x, 4) << ", " << fmt(impulse.y, 4) << ", " << fmt(impulse.z, 4)
                      << ") N*s, weight * t = " << fmt(expected, 4) << " N*s\n";
            check(impulse.y < 0.0f, "the reaction does not point along gravity");
            check(std::abs(impulse.y) > 0.7f * expected && std::abs(impulse.y) < 1.3f * expected,
                  "the reaction is not the liquid's weight");
            check(std::abs(impulse.x) + std::abs(impulse.z) < 0.1f * std::abs(impulse.y), "the reaction is not vertical");
        }
    }


    // A convex hull collider (the planes of a skinned bone's skin): a roof
    // the liquid is poured on stays outside it, runs off both slopes, and is
    // not held up the way the box round the same hull would hold it.
    void testHullCollider(compute::Context &context) {
        MpmSolver solver{context};
        const uint32_t water = solver.addMaterial(fluid::Material::water());
        fluid::StepParams params = boxed({-0.3f, 0.0f, -0.12f}, {0.3f, 0.5f, 0.12f});
        // Local frame: a prism along z, 0.1 below the origin, its ridge 0.05 above, sides sloping at 53 degrees.
        fluid::Collider roof{.shape = fluid::ColliderShape::Hull, .position = {0.0f, 0.1f, 0.0f},
                             .extents = glm::vec3{0.3f}};
        roof.hull = {glm::vec4{0.6f, 0.8f, 0.0f, 0.04f},  glm::vec4{-0.6f, 0.8f, 0.0f, 0.04f},
                     glm::vec4{0.0f, -1.0f, 0.0f, 0.1f}, glm::vec4{1.0f, 0.0f, 0.0f, 0.12f},
                     glm::vec4{-1.0f, 0.0f, 0.0f, 0.12f}, glm::vec4{0.0f, 0.0f, 1.0f, 0.12f},
                     glm::vec4{0.0f, 0.0f, -1.0f, 0.12f}};
        params.colliders = std::span{&roof, 1};
        const auto emitted = block(solver, {-0.03f, 0.22f, -0.05f}, {0.03f, 0.28f, 0.05f}, water);
        solver.emit(emitted);
        fluid::Report report = run(solver, params, 150);
        const auto particles = download(context, solver, report.particles);
        check(finite(particles) && particles.size() == emitted.size(), "the roof pour lost particles");
        float deepest = 1.0f;
        std::size_t left = 0, right = 0;
        for (const Particle &p : particles) {
            const glm::vec3 local = p.position - roof.position;
            float d = -1.0e9f;
            for (const glm::vec4 &plane : roof.hull) d = std::max(d, glm::dot(glm::vec3{plane}, local) - plane.w);
            deepest = std::min(deepest, d);
            if (p.position.x < -0.05f) ++left;
            if (p.position.x > 0.05f) ++right;
        }
        std::cout << "hull: " << particles.size() << " particles round a roof, deepest " << fmt(deepest * 1000, 3)
                  << " mm inside; " << left << " left of it, " << right << " right\n";
        check(deepest > -1.5e-3f, "a particle ended up inside the hull");
        // The box round the roof has a flat top 0.05 over the ridge: nothing
        // poured on it would end beside it with this much on each side.
        check(left > particles.size() / 5 && right > particles.size() / 5, "the pour did not run off both slopes");
        // A reaction: the hull carries what rests on it.
        check(report.colliderImpulses.size() == 1, "one impulse for the hull");
    }

    // Smears: liquid sliding over a collider that takes stains leaves strips
    // of its volume on it and runs out as it gives it up. The volume is the
    // particle's: what was emitted is what is left plus what the smears took,
    // and a particle gone has given all of it (never more).
    void testSmears(compute::Context &context) {
        struct Outcome {
            std::size_t emitted{}, live{}, smears{}, onOther{};
            double volume{};
            float restVolume{};
        };
        const auto slide = [&](const bool smears) {
            MpmSolver solver{context};
            const uint32_t water = solver.addMaterial(fluid::Material::water());
            fluid::StepParams params = boxed({-0.7f, 0.0f, -0.12f}, {0.7f, 0.8f, 0.12f});
            // A metre of ramp, 20 degrees, high at +x.
            fluid::Collider ramp{.shape = fluid::ColliderShape::Box, .position = {0.0f, 0.3f, 0.0f},
                                 .rotation = glm::angleAxis(0.35f, glm::vec3{0, 0, 1}), .extents = {0.5f, 0.01f, 0.2f}};
            ramp.smears = smears;
            params.colliders = std::span{&ramp, 1};
            // A trickle: lone drops (a body of liquid wets a surface once, at
            // its front, so only liquid on its own gives up its volume to it).
            std::vector<fluid::EmitParticle> emitted;
            const float gap = 3.0f * solver.particleSpacing();
            for (int row = 0; row < 3; ++row)
                for (int column = 0; column < 6; ++column)
                    emitted.push_back({{0.20f + gap * static_cast<float>(column), 0.42f + 0.02f * static_cast<float>(column),
                                        -0.06f + gap * static_cast<float>(row)}, water, glm::vec3{0.0f}, 0.0f});
            solver.emit(emitted);
            Outcome out;
            out.emitted = emitted.size();
            out.restVolume = solver.particleVolume();
            std::optional<fluid::Report> last;
            for (int f = 0; f < 240; ++f) {
                solver.step(params);
                while (auto report = solver.takeReport()) {
                    for (const fluid::Impact &impact : report->impacts) {
                        if (impact.absorbed != fluid::Impact::kSmear) continue;
                        ++out.smears;
                        out.volume += impact.volume;
                        if (impact.collider != 0) ++out.onOther;
                    }
                    last = std::move(report);
                }
            }
            // Flush the reports still in flight.
            for (int f = 0; f < 6; ++f) {
                solver.step(params);
                while (auto report = solver.takeReport()) {
                    for (const fluid::Impact &impact : report->impacts)
                        if (impact.absorbed == fluid::Impact::kSmear) {
                            ++out.smears;
                            out.volume += impact.volume;
                        }
                    last = std::move(report);
                }
            }
            check(last.has_value(), "the slide reported");
            out.live = last->particles;
            return out;
        };
        const Outcome wet = slide(true);
        const Outcome dry = slide(false);
        const double spent = static_cast<double>(wet.emitted - wet.live) * wet.restVolume;
        const double all = static_cast<double>(wet.emitted) * wet.restVolume;
        std::cout << "smears: " << wet.smears << " strips took " << fmt(wet.volume * 1.0e6, 3) << " ml of "
                  << fmt(all * 1.0e6, 3) << " ml; " << wet.emitted - wet.live << " of " << wet.emitted
                  << " particles used up (" << fmt(spent * 1.0e6, 3) << " ml); without the flag " << dry.smears
                  << " strips, " << dry.emitted - dry.live << " particles gone\n";
        check(wet.smears > 0 && wet.volume > 0.0, "sliding liquid left no smears");
        check(wet.onOther == 0, "a smear named a collider it did not slide on");
        check(dry.smears == 0 && dry.live == dry.emitted, "a collider that does not take stains was smeared");
        check(wet.volume >= spent * 0.995, "a used-up particle gave less than all its volume");
        check(wet.volume <= all * 1.005, "the smears took more than the liquid there was");
        check(wet.live < wet.emitted, "sliding over the ramp used no particle up");
    }

    // Open water: liquid that goes under the surface of a body of water leaves
    // the solver there as a kWater impact carrying its exact volume, and the
    // totals balance. Bulk particles are exact (whole particles' units); drops
    // are whole units each of the sphere their diameter makes.
    void testWater(compute::Context &context) {
        struct Outcome {
            uint64_t units{};
            uint64_t sunkParticles{};
            std::size_t live{};
            std::size_t sprayLive{};
            double sprayExpected{};
            uint64_t bulkUnits{};
            std::size_t bulkEmitted{};
            std::size_t waterImpacts{};
            bool allInside{true};
        };
        const auto pour = [&](const bool withWater, const bool sinks) {
            MpmSolver solver{context};
            const uint32_t water = solver.addMaterial(fluid::Material::water());
            fluid::StepParams params = boxed({-0.7f, -0.3f, -0.4f}, {0.7f, 1.0f, 0.4f});
            if (withWater) {
                fluid::StepParams::Water body;
                body.min = {-0.7f, -0.4f};
                body.max = {0.7f, 0.4f};
                body.level = 0.2f;
                body.slopeX = 0.1f; // a slanted surface: the plane is honoured
                params.waters.push_back(body);
                params.waterMask = sinks ? (1u << water) : 0u;
            }
            std::vector<fluid::EmitParticle> emitted;
            const float gap = solver.particleSpacing();
            for (int z = 0; z < 4; ++z)
                for (int y = 0; y < 4; ++y)
                    for (int x = 0; x < 4; ++x)
                        emitted.push_back({{-0.1f + gap * static_cast<float>(x), 0.45f + gap * static_cast<float>(y),
                                            -0.1f + gap * static_cast<float>(z)}, water, {0.0f, -1.0f, 0.0f}, 0.0f});
            solver.emit(emitted);
            std::vector<fluid::SprayDrop> drops;
            Outcome out;
            for (int n = 0; n < 120; ++n) {
                const float d = 0.0010f + 0.0004f * static_cast<float>(n % 4);
                drops.push_back({{0.25f + 0.004f * static_cast<float>(n % 12), 0.5f + 0.004f * static_cast<float>(n / 12), 0.05f},
                                 d, {0.0f, -0.5f, 0.0f}, water, static_cast<uint32_t>(n + 1)});
                out.sprayExpected += std::numbers::pi / 6.0 * static_cast<double>(d) * d * d;
            }
            solver.emitSpray(drops);
            out.bulkEmitted = emitted.size();
            const auto absorb = [&](const fluid::Report &report) {
                for (const fluid::Impact &impact : report.impacts) {
                    if (impact.absorbed != fluid::Impact::kWater) continue;
                    ++out.waterImpacts;
                    out.units += impact.particle;
                    const float level = 0.2f + 0.1f * impact.position.x;
                    if (impact.position.y > level + 1.0e-3f || impact.position.x < -0.7f || impact.position.x > 0.7f)
                        out.allInside = false;
                }
            };
            std::optional<fluid::Report> last;
            for (int f = 0; f < 360; ++f) {
                solver.step(params);
                while (auto report = solver.takeReport()) {
                    absorb(*report);
                    last = std::move(report);
                }
            }
            for (int f = 0; f < 8; ++f) {
                solver.step(params);
                while (auto report = solver.takeReport()) {
                    absorb(*report);
                    last = std::move(report);
                }
            }
            check(last.has_value(), "the pour reported");
            out.live = last->particles;
            out.sprayLive = last->sprayDrops;
            out.bulkUnits = static_cast<uint64_t>(std::llround(static_cast<double>(solver.particleVolume()) / MpmSolver::kSprayVolumeUnit)) *
                          out.bulkEmitted;
            return out;
        };
        const Outcome into = pour(true, true);
        const Outcome ignored = pour(true, false);
        const Outcome none = pour(false, true);
        const double sunk = static_cast<double>(into.units) * 1.0e-15;
        const double expected = static_cast<double>(into.bulkUnits) * 1.0e-15 + into.sprayExpected;
        std::cout << "water: " << into.waterImpacts << " records took " << fmt(sunk * 1.0e6, 4) << " ml of "
                  << fmt(expected * 1.0e6, 4) << " ml emitted; live after " << into.live << " bulk, " << into.sprayLive
                  << " spray; masked out: " << ignored.waterImpacts << " records, " << ignored.live << " bulk left; no water: "
                  << none.waterImpacts << " records\n";
        check(into.live == 0 && into.sprayLive == 0, "liquid under the water's surface stayed in the solver");
        check(into.allInside, "a record was made above the surface or outside the footprint");
        check(std::abs(sunk - expected) <= 2.0e-6 * expected + 1.0e-15,
              "the volume that went into the water is not the volume that was poured");
        check(ignored.waterImpacts == 0 && none.waterImpacts == 0, "a liquid the water does not take, or no water, made a record");
        check(none.live + none.sprayLive > 0 || none.waterImpacts == 0, "without water the liquid is left to the solver");
    }

    // LiquidWorld as a renderer drives it: each frame recorded, its report
    // retired frames later. Liquid emitted while the newest report knows
    // nothing of it, far below and beside the liquid that report saw, keeps
    // its place: the grid is placed under it too, not just under the
    // reported bounds (gather would hold it at the grid's edge).
    void testInFlightEmits(compute::Context &context) {
        fluid::LiquidWorld world{context, MpmSolver::Settings{.capacity = 8192, .maxBlocks = 1024}};
        const auto lattice = [&](const glm::vec3 centre) {
            return block(world.solver(), centre - glm::vec3{0.03f}, centre + glm::vec3{0.03f}, 0u);
        };
        fluid::LiquidFrame first;
        first.dt = 1.0f / 60.0f;
        first.gravity = glm::vec3{0.0f};
        first.materials = {fluid::Material::water()};
        first.emits = lattice({0.0f, 5.0f, 0.0f});
        world.step(first); // reported: the liquid is all near y = 5
        (void)world.takeResults();

        // Recorded, not yet retired: a frame emitting 3 m away, 5 m down,
        // then two more with nothing new.
        std::vector<uint64_t> inFlight;
        for (int f = 0; f < 3; ++f) {
            fluid::LiquidFrame frame;
            frame.dt = 1.0f / 60.0f;
            frame.gravity = glm::vec3{0.0f};
            if (f == 0)
                frame.emits = lattice({3.0f, 0.0f, -3.0f});
            world.apply(frame);
            context.submitAndWait([&](const vk::CommandBuffer commands) { inFlight.push_back(world.record(commands)); });
        }
        for (const uint64_t frame : inFlight)
            world.retire(frame);
        const std::vector<fluid::LiquidResult> results = world.takeResults();
        check(!results.empty() && results.back().report.hasBounds, "the in-flight frames report back");
        const fluid::Report &report = results.back().report;
        std::cout << "in-flight emits: bounds (" << fmt(report.boundsMin.x, 2) << ", " << fmt(report.boundsMin.y, 2)
                  << ", " << fmt(report.boundsMin.z, 2) << ") - (" << fmt(report.boundsMax.x, 2) << ", "
                  << fmt(report.boundsMax.y, 2) << ", " << fmt(report.boundsMax.z, 2) << "), " << report.particles
                  << " particles\n";
        check(report.particles == 2 * first.emits.size(), "both blocks are simulated");
        check(report.boundsMin.y < 0.1f && report.boundsMax.x > 2.9f && report.boundsMin.z < -2.9f,
              "liquid emitted between reports stays where it was emitted");
    }

    void testPerformance(compute::Context &context) {
        MpmSolver solver{context};
        const uint32_t water = solver.addMaterial(fluid::Material::water());
        const auto emitted = block(solver, {0.0f, 0.0f, 0.0f}, {0.24f, 0.24f, 0.24f}, water);
        solver.emit(emitted);
        const fluid::StepParams params = boxed({0.0f, 0.0f, 0.0f}, {0.6f, 0.5f, 0.24f});
        run(solver, params, 20);
        if (!solver.timingSupported()) {
            std::cout << "performance: GPU timestamps unsupported, skipped timing\n";
            return;
        }
        std::map<std::string, double> sums;
        double total = 0.0;
        uint32_t substeps = 0, blocks = 0;
        constexpr int frames = 20;
        for (int f = 0; f < frames; ++f) {
            const auto report = run(solver, params, 1);
            substeps += report.substeps;
            blocks = std::max(blocks, report.activeBlocks);
            for (const auto &[label, ms] : solver.timings()) {
                sums[label] += ms;
                total += ms;
            }
        }
        std::cout << "performance: " << emitted.size() << " particles, " << fmt(total / frames, 3)
                  << " GPU ms per step (1/60 s, " << fmt(static_cast<double>(substeps) / frames, 1)
                  << " substeps avg, up to " << blocks << " grid blocks);";
        for (const auto &[label, ms] : sums) std::cout << ' ' << label << ' ' << fmt(ms / frames, 3);
        std::cout << '\n';
        check(total / frames < 8.0, "a step takes 8 ms or more");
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
        const auto started = std::chrono::steady_clock::now();
        testCompaction(context);
        testDeterminism(context);
        testDamBreak(context);
        testViscosity(context);
        testDrops(context);
        testHoneyJetDoesNotSplay(context);
        testGelatin(context);
        testHighGelatinDrop(context);
        testColliders(context);
        testHullCollider(context);
        testSmears(context);
        testWater(context);
        testInFlightEmits(context);
        testPerformance(context);
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        std::cout << "mpm tests passed in " << fmt(seconds, 1) << " s\n";
    } catch (const std::exception &error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
