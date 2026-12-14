#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numbers>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "compute/context.hxx"
#include "fluid/mpm_solver.hxx"
#include "render/device.hxx"

// The MPM solver's spray tier (fluid/mpm_solver.hxx SprayDrop) on a
// headless device: two drops on a collision course merge into one (volume
// exact, momentum kept), spray falling into a pool is absorbed into the
// bulk, spray striking a wall becomes deposits there, a fast lone bulk
// particle breaks up into spray, and in a closed box the bulk, the spray,
// the reservoir and the deposits keep the total volume over many frames.
// Also every spray kernel is in MpmSolver::kernels() (the prewarm list), and
// the GPU time of a busy spray. Exits 77 (skipped) without a Vulkan device.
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
        out << std::setprecision(precision) << v;
        return out.str();
    }

    double dropVolume(const float diameter) {
        // As MpmSolver rounds it: whole units.
        const double d = diameter;
        return std::round(std::numbers::pi / 6.0 * d * d * d / MpmSolver::kSprayVolumeUnit) *
               MpmSolver::kSprayVolumeUnit;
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

    std::vector<fluid::EmitParticle> block(const MpmSolver &solver, const glm::vec3 min, const glm::vec3 max,
                                           const uint32_t material) {
        std::vector<fluid::EmitParticle> out;
        const float s = solver.particleSpacing();
        for (float z = min.z + 0.5f * s; z < max.z; z += s)
            for (float y = min.y + 0.5f * s; y < max.y; y += s)
                for (float x = min.x + 0.5f * s; x < max.x; x += s)
                    out.push_back(fluid::EmitParticle{glm::vec3{x, y, z}, material, glm::vec3{0.0f}, 0.0f});
        return out;
    }

    // A cone of drops from `origin` (deterministic pseudo-random).
    std::vector<fluid::SprayDrop> cone(const glm::vec3 origin, const glm::vec3 velocity, const int count,
                                       const float spread, const uint32_t material, const uint32_t group,
                                       uint32_t seed = 12345u) {
        std::vector<fluid::SprayDrop> out;
        const auto next = [&seed] {
            seed = seed * 1664525u + 1013904223u;
            return static_cast<float>(seed >> 8) / static_cast<float>(1u << 24);
        };
        const glm::vec3 axis = glm::normalize(velocity);
        const glm::vec3 side = glm::normalize(glm::cross(axis, std::abs(axis.y) < 0.9f ? glm::vec3{0, 1, 0}
                                                                                       : glm::vec3{1, 0, 0}));
        const glm::vec3 up = glm::cross(side, axis);
        for (int i = 0; i < count; ++i) {
            const float angle = spread * std::sqrt(next());
            const float around = 6.2831853f * next();
            const glm::vec3 dir = std::cos(angle) * axis + std::sin(angle) * (std::cos(around) * side +
                                                                               std::sin(around) * up);
            const float diameter = 0.0003f * std::pow(10.0f, next()); // 0.3-3 mm, log-uniform
            out.push_back(fluid::SprayDrop{origin, diameter, dir * glm::length(velocity) * (0.8f + 0.4f * next()),
                                           material, group});
        }
        return out;
    }

    // Total volume of the spray deposits in a report.
    double deposited(const fluid::Report &report, uint32_t *count = nullptr) {
        double total = 0.0;
        for (const fluid::Impact &impact : report.impacts)
            if (impact.absorbed == fluid::Impact::kSprayDeposit) {
                total += impact.volume;
                if (count != nullptr)
                    ++*count;
            }
        return total;
    }

    double sprayVolume(MpmSolver &solver) {
        double total = 0.0;
        for (const MpmSolver::SprayState &drop : solver.downloadSpray())
            total += drop.volume;
        return total;
    }

    void testKernelsListed() {
        const auto kernels = MpmSolver::kernels();
        for (const std::string_view name : {"mpm/spray_keys.comp", "mpm/spray_gather.comp", "mpm/spray_pair.comp",
                                            "mpm/spray_step.comp"}) {
            check(std::ranges::any_of(kernels, [&](const compute::KernelSpec &spec) { return spec.name == name; }),
                  std::string{name} + " is not in MpmSolver::kernels() (it would not be prewarmed)");
        }
        std::cout << "  spray kernels listed for prewarm\n";
    }

    // Two drops head-on, 8 cm apart closing at 6 m/s: they meet 13 ms into
    // a 1/60 s frame. Checked only at the frame's end they would already have
    // passed through each other (their centres 2 cm apart the other way).
    void testMerge(compute::Context &context) {
        MpmSolver solver{context};
        const uint32_t water = solver.addMaterial(fluid::Material::water());
        const float dA = 0.002f, dB = 0.0015f;
        const glm::vec3 vA{3.0f, 0.0f, 0.0f}, vB{-3.0f, 0.0f, 0.0f};
        const std::vector<fluid::SprayDrop> drops{
            {glm::vec3{-0.04f, 1.0f, 0.0f}, dA, vA, water, 1u},
            {glm::vec3{0.04f, 1.0f, 0.0f}, dB, vB, water, 2u},
        };
        solver.emitSpray(drops);
        fluid::StepParams params;
        params.gravity = glm::vec3{0.0f};
        params.domainMin = glm::vec3{-0.5f};
        params.domainMax = glm::vec3{0.5f, 1.5f, 0.5f};
        solver.step(params);
        const auto report = solver.takeReport();
        check(report.has_value(), "a report came back");
        const auto left = solver.downloadSpray();
        check(left.size() == 1, "the drops did not merge into one (" + std::to_string(left.size()) + " left)");
        check(report->sprayMerged == 1, "one merge reported");
        const double expectedVolume = dropVolume(dA) + dropVolume(dB);
        check(std::abs(left[0].volume - expectedVolume) < 0.5 * MpmSolver::kSprayVolumeUnit,
              "merged volume " + fmt(left[0].volume, 10) + " is not the sum " + fmt(expectedVolume, 10));
        // Momentum (per unit density): kept by the merge; air drag over the
        // rest of the frame takes well under 1% at these sizes and speeds.
        const glm::dvec3 before = dropVolume(dA) * glm::dvec3{vA} + dropVolume(dB) * glm::dvec3{vB};
        const glm::dvec3 after = left[0].volume * glm::dvec3{left[0].velocity};
        const double scale = dropVolume(dA) * 3.0;
        check(glm::length(after - before) < 0.01 * scale,
              "momentum not conserved: before " + fmt(before.x, 6) + " after " + fmt(after.x, 6));
        // The centre of mass flies on: at the frame's end the merged drop is
        // where the pair's centre of mass would be.
        const double t = params.dt;
        const glm::dvec3 com = (dropVolume(dA) * (glm::dvec3{-0.04, 1.0, 0.0} + glm::dvec3{vA} * t) +
                                dropVolume(dB) * (glm::dvec3{0.04, 1.0, 0.0} + glm::dvec3{vB} * t)) /
                               expectedVolume;
        check(glm::length(glm::dvec3{left[0].position} - com) < 1.0e-3,
              "the merged drop is not at the pair's centre of mass");
        std::cout << "  merge: one drop, volume exact, momentum error "
                  << fmt(glm::length(after - before) / scale * 100.0, 3) << "% (air drag)\n";

        // Drops of one group never merge (they leave one place together).
        MpmSolver same{context};
        same.addMaterial(fluid::Material::water());
        std::vector<fluid::SprayDrop> together = drops;
        together[1].group = 1u;
        same.emitSpray(together);
        same.step(params);
        check(same.downloadSpray().size() == 2, "drops of one group merged");
    }

    // Spray falling onto a pool at rest: every drop that reaches it is
    // absorbed; the bulk gains whole particles, the remainder waits.
    void testAbsorbed(compute::Context &context) {
        MpmSolver solver{context};
        const uint32_t water = solver.addMaterial(fluid::Material::water());
        const glm::vec3 lo{-0.2f, 0.0f, -0.2f}, hi{0.2f, 0.4f, 0.2f};
        const auto pool = block(solver, lo, glm::vec3{hi.x, 0.06f, hi.z}, water);
        solver.emit(pool);
        const fluid::StepParams params = boxed(lo, hi);
        for (int f = 0; f < 30; ++f)
            solver.step(params); // let it settle
        (void)solver.takeReport();
        const auto spray = cone(glm::vec3{0.0f, 0.3f, 0.0f}, glm::vec3{0.0f, -1.0f, 0.0f}, 4000, 0.25f, water, 7u);
        double emitted = 0.0;
        for (const auto &drop : spray)
            emitted += dropVolume(drop.diameter);
        solver.emitSpray(spray);
        uint32_t absorbed = 0, deposits = 0;
        uint32_t particles = 0;
        double depositedVolume = 0.0;
        for (int f = 0; f < 60; ++f) {
            solver.step(params);
            if (auto report = solver.takeReport()) {
                absorbed += report->sprayAbsorbed;
                depositedVolume += deposited(*report, &deposits);
                particles = report->particles;
            }
        }
        const auto left = solver.downloadSpray();
        const double bulkGain = (static_cast<double>(particles) - static_cast<double>(pool.size())) *
                                solver.particleVolume();
        std::cout << "  pool: absorbed " << absorbed << ", deposited " << deposits << ", flying " << left.size() << "\n";
        check(left.empty(), std::to_string(left.size()) + " drops still fly over the pool");
        check(absorbed > 3500, "only " + std::to_string(absorbed) + " of 4000 drops were absorbed");
        const double total = bulkGain + solver.sprayReservoir() + depositedVolume;
        const double err = std::abs(total - emitted) / emitted;
        std::cout << "  absorbed: " << absorbed << " drops (" << deposits << " deposited at the walls), bulk +"
                  << (particles - pool.size()) << " particles, reservoir " << fmt(solver.sprayReservoir() * 1e9, 4)
                  << " mm^3, volume error " << fmt(err * 100.0, 3) << "%\n";
        check(deposits < 200, "most drops should reach the pool, not the walls");
        check(particles > pool.size(), "the bulk gained no particle");
        check(err < 1.0e-5, "absorbed volume is not conserved");
    }

    // Spray thrown at a wall (a box collider): deposits on its face, with
    // the drops' whole volume, and nothing left in the air.
    void testWall(compute::Context &context) {
        MpmSolver solver{context};
        const uint32_t blood = solver.addMaterial(fluid::Material::blood());
        fluid::Collider wall;
        wall.shape = fluid::ColliderShape::Box;
        wall.position = glm::vec3{0.5f, 1.0f, 0.0f};
        wall.extents = glm::vec3{0.02f, 0.5f, 0.5f};
        std::vector<fluid::Collider> colliders{wall};
        fluid::StepParams params;
        params.domainMin = glm::vec3{-0.5f, 0.0f, -0.5f};
        params.domainMax = glm::vec3{0.6f, 1.5f, 0.5f};
        params.colliders = colliders;
        const auto spray = cone(glm::vec3{0.0f, 1.0f, 0.0f}, glm::vec3{6.0f, 0.5f, 0.0f}, 2000, 0.15f, blood, 3u);
        double emitted = 0.0;
        for (const auto &drop : spray)
            emitted += dropVolume(drop.diameter);
        solver.emitSpray(spray);
        double total = 0.0;
        uint32_t deposits = 0;
        bool onFace = true, facing = true, struckWall = true;
        for (int f = 0; f < 20; ++f) {
            solver.step(params);
            if (auto report = solver.takeReport()) {
                total += deposited(*report, &deposits);
                for (const fluid::Impact &impact : report->impacts) {
                    if (impact.absorbed != fluid::Impact::kSprayDeposit)
                        continue;
                    onFace = onFace && std::abs(impact.position.x - 0.48f) < 0.002f;
                    facing = facing && impact.normal.x < -0.99f;
                    struckWall = struckWall && impact.collider == 0u && impact.speed > 1.0f;
                }
            }
        }
        const auto left = solver.downloadSpray();
        std::cout << "  wall: " << deposits << " deposits, " << fmt(total / emitted * 100.0, 6)
                  << "% of the volume, " << left.size() << " drops left\n";
        check(left.empty(), std::to_string(left.size()) + " drops did not reach the wall");
        check(deposits == spray.size(), "deposits " + std::to_string(deposits) + " != drops " +
                                            std::to_string(spray.size()));
        check(std::abs(total - emitted) / emitted < 1.0e-5, "deposited volume differs from the spray's");
        check(onFace, "a deposit is not on the wall's face");
        check(facing, "a deposit's normal does not face the drops");
        check(struckWall, "a deposit has the wrong collider or no approach speed");
    }

    // A lone bulk particle flying fast enough for the air to shatter it
    // (Weber number over 12: about 8.8 m/s for water) breaks up into spray
    // of its volume; one as lone but slower, or of honey, does not.
    void testBreakup(compute::Context &context) {
        MpmSolver solver{context};
        const uint32_t water = solver.addMaterial(fluid::Material::water());
        const uint32_t honey = solver.addMaterial(fluid::Material::honey());
        const std::vector<fluid::EmitParticle> lone{
            {glm::vec3{0.0f, 1.0f, 0.0f}, water, glm::vec3{9.0f, 6.0f, 0.0f}, 0.0f},
            {glm::vec3{0.5f, 1.0f, 0.0f}, water, glm::vec3{0.0f, 7.0f, 0.0f}, 0.0f},  // under Weber 12
            {glm::vec3{-0.5f, 1.0f, 0.0f}, honey, glm::vec3{0.0f, 12.0f, 0.0f}, 0.0f}, // too viscous
        };
        solver.emit(lone);
        fluid::StepParams params;
        params.domainMin = glm::vec3{-1.0f, 0.0f, -1.0f};
        params.domainMax = glm::vec3{1.0f, 2.0f, 1.0f};
        params.domainMin = glm::vec3{-2.0f, 0.0f, -2.0f};
        params.domainMax = glm::vec3{2.0f, 3.0f, 2.0f};
        params.sprayMask = (1u << water) | (1u << honey);
        solver.step(params);
        solver.step(params);
        const auto report = solver.takeReport();
        check(report.has_value(), "a report came back");
        const auto drops = solver.downloadSpray();
        double volume = 0.0;
        glm::dvec3 momentum{0.0};
        for (const auto &drop : drops) {
            volume += drop.volume;
            momentum += drop.volume * glm::dvec3{drop.velocity};
        }
        check(report->particles == 2, "the fast particle is still in the bulk, or another broke up (" +
                                          std::to_string(report->particles) + " particles)");
        check(drops.size() == solver.settings().dropsPerParticle,
              std::to_string(drops.size()) + " drops from one particle");
        check(std::abs(volume - solver.particleVolume()) / solver.particleVolume() < 1.0e-6,
              "the drops' volume " + fmt(volume, 8) + " is not the particle's");
        check(momentum.x > 0.0 && momentum.y / momentum.x > 0.3, "the drops do not carry the particle's motion");
        std::cout << "  break-up: 1 particle -> " << drops.size() << " drops, volume exact\n";
    }

    // A closed box: a pool, a fast blob that breaks up, spray into the walls
    // and the pool. Bulk + spray + reservoir + deposits stays the total.
    void testConservation(compute::Context &context) {
        MpmSolver solver{context};
        const uint32_t water = solver.addMaterial(fluid::Material::water());
        const glm::vec3 lo{-0.25f, 0.0f, -0.25f}, hi{0.25f, 0.5f, 0.25f};
        const auto pool = block(solver, lo, glm::vec3{hi.x, 0.04f, hi.z}, water);
        solver.emit(pool);
        std::vector<fluid::EmitParticle> blob;
        const float s = solver.particleSpacing();
        for (int i = 0; i < 6; ++i)
            for (int j = 0; j < 6; ++j)
                blob.push_back(fluid::EmitParticle{glm::vec3{-0.1f + 2.5f * s * i, 0.2f, -0.1f + 2.5f * s * j}, water,
                                                   glm::vec3{4.0f, 9.0f, 1.0f}, 0.0f});
        solver.emit(blob);
        // Four sprays crossing each other (drops of different groups merge).
        std::vector<fluid::SprayDrop> spray;
        for (uint32_t k = 0; k < 4; ++k) {
            const float angle = 1.5707963f * static_cast<float>(k);
            const glm::vec3 out{std::cos(angle), 0.0f, std::sin(angle)};
            const auto part = cone(glm::vec3{0.0f, 0.25f, 0.0f} + 0.15f * out, -2.5f * out + glm::vec3{0.0f, 1.0f, 0.0f},
                                   5000, 0.5f, water, 9u + k, 99u + k);
            spray.insert(spray.end(), part.begin(), part.end());
        }
        solver.emitSpray(spray);
        double total = static_cast<double>(pool.size() + blob.size()) * solver.particleVolume();
        for (const auto &drop : spray)
            total += dropVolume(drop.diameter);

        fluid::StepParams params = boxed(lo, hi);
        params.sprayMask = 1u << water;
        double depositedVolume = 0.0;
        uint32_t brokenUp = 0, merged = 0, absorbed = 0, deposits = 0;
        uint32_t particles = 0;
        double worst = 0.0;
        for (int f = 0; f < 120; ++f) {
            solver.step(params);
            auto report = solver.takeReport();
            check(report.has_value(), "a report came back");
            check(report->lostBlocks == 0 && !report->massOverflow, "the grid lost mass");
            depositedVolume += deposited(*report, &deposits);
            brokenUp += report->sprayBrokenUp;
            merged += report->sprayMerged;
            absorbed += report->sprayAbsorbed;
            // Particles that broke up this frame are still counted until
            // the next frame's compaction; their drops already fly.
            particles = report->particles - report->sprayBrokenUp;
            if (f % 20 == 19 || f == 0) {
                const double now = static_cast<double>(particles) * solver.particleVolume() + sprayVolume(solver) +
                                   solver.sprayReservoir() + depositedVolume;
                worst = std::max(worst, std::abs(now - total) / total);
            }
        }
        std::cout << "  closed box: " << brokenUp << " particles broke up, " << merged << " merges, " << absorbed
                  << " absorbed, " << deposits << " deposits; worst volume error " << fmt(worst * 100.0, 3) << "%\n";
        check(brokenUp > 0, "nothing broke up");
        check(merged > 0, "nothing merged");
        check(absorbed > 0, "nothing was absorbed");
        check(deposits > 0, "nothing was deposited");
        // Every count is whole units or whole particles; only float sums of
        // the deposits' volumes round.
        check(worst < 1.0e-5, "total volume drifted by " + fmt(worst * 100.0, 4) + "%");
    }

    // GPU time of a busy spray: 100k drops in flight beside 20k of bulk.
    void testPerformance(compute::Context &context) {
        MpmSolver solver{context};
        const uint32_t water = solver.addMaterial(fluid::Material::water());
        const glm::vec3 lo{-1.0f, 0.0f, -1.0f}, hi{1.0f, 2.0f, 1.0f};
        solver.emit(block(solver, glm::vec3{-0.3f, 0.0f, -0.3f}, glm::vec3{0.3f, 0.03f, 0.3f}, water));
        fluid::StepParams params = boxed(lo, hi);
        params.sprayMask = 1u << water;
        for (int k = 0; k < 10; ++k)
            solver.emitSpray(cone(glm::vec3{0.1f * k - 0.5f, 0.5f, 0.0f}, glm::vec3{1.0f, 3.0f, 0.0f}, 10000, 1.0f,
                                  water, 100u + k, 77u + k));
        std::vector<std::pair<std::string, double>> timings;
        uint32_t drops = 0;
        for (int f = 0; f < 12; ++f) {
            solver.step(params);
            if (auto report = solver.takeReport())
                drops = report->sprayDrops;
            if (f >= 4)
                timings = solver.timings();
        }
        double spray = 0.0, all = 0.0;
        for (const auto &[name, ms] : timings) {
            all += ms;
            if (name.starts_with("spray"))
                spray += ms;
        }
        if (solver.timingSupported()) {
            std::cout << "  busy spray: " << drops << " drops beside 25k of bulk, spray " << fmt(spray, 3) << " ms of "
                      << fmt(all, 3) << " ms GPU per frame (";
            for (const auto &[name, ms] : timings)
                std::cout << name << " " << fmt(ms, 2) << " ";
            std::cout << ")\n";
        }
        check(drops > 50000, "the spray did not stay in flight");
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
        testKernelsListed();
        testMerge(context);
        testWall(context);
        testBreakup(context);
        testAbsorbed(context);
        testConservation(context);
        testPerformance(context);
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        std::cout << "spray tests passed in " << fmt(seconds, 3) << " s\n";
    } catch (const std::exception &error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
