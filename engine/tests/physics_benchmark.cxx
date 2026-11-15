#include <algorithm>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string_view>

#include "engine/core/world/world.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/render/part_instance.hxx"
#include "engine/render/visual_scene.hxx"

namespace {
    using namespace york::engine;
    namespace physics = york::engine::physics;

    struct Measurement {
        double elapsed{};
        double collision{};
        double solver{};
        double p95{};
        double maximum{};
        std::size_t contacts{};
        std::size_t sleeping{};
    };

    // Replays the showcase's floor, bricks and player at its default settings.
    // Startup and impact timings include writeback and contact notifications.
    void runShowcaseImpact(unsigned workers, bool at300Hz) {
        World world;
        VisualScene visual{world};
        physics::Simulation simulation{world, {.fixedTimeStep = at300Hz ? 1.0f / 300.0f : 1.0f / 120.0f,
            .substeps = at300Hz ? 1u : 8u, .solverIterations = at300Hz ? 8u : 16u,
            .workerCount = workers}};
        auto floor = std::make_unique<Part>(Part::Shape::Box, glm::vec3{30.0f, 1.0f, 30.0f});
        floor->setPosition({0.0f, -0.5f, 0.0f});
        world.addChild(std::move(floor));
        for (int stack = 0; stack < 3; ++stack)
            for (int level = 0; level < 4; ++level)
                for (int column = 0; column < 2; ++column) {
                    auto brick = std::make_unique<Part>(Part::Shape::Box, glm::vec3{1.0f, 0.5f, 0.65f});
                    brick->setBodyMode(physics::BodyMode::Dynamic);
                    brick->setPosition({(stack - 1) * 3.2f + (column - 0.5f) * 1.03f,
                                        0.255f + level * 0.51f, -4.0f});
                    world.addChild(std::move(brick));
                }
        auto player = std::make_unique<PhysicalInstance>();
        physics::Collider capsule;
        capsule.geometry = physics::Shapes::Capsule{0.35f, 1.1f};
        capsule.material.friction = 0.0f;
        player->setColliders({capsule});
        player->setBodyMode(physics::BodyMode::Dynamic);
        player->setMass(70.0f);
        player->setPosition({-0.515f, 1.0f, -1.5f});
        auto *playerPart = player.get();
        world.addChild(std::move(player));
        const auto playerBody = simulation.bodyFor(*playerPart).value();
        auto measure = [&](const char *phase, int ticks, bool move) {
            std::vector<double> times;
            double collision = 0.0, solver = 0.0;
            for (int tick = 0; tick < ticks; ++tick) {
                if (move && tick % (at300Hz ? 5 : 2) == 0) {
                    glm::vec3 velocity = simulation.body(playerBody)->linearVelocity;
                    velocity.x = 0.0f;
                    velocity.z = -4.5f;
                    simulation.setLinearVelocity(playerBody, velocity);
                    simulation.setAngularVelocity(playerBody, glm::vec3{0.0f});
                    playerPart->setRotation(glm::quat{1.0f, 0.0f, 0.0f, 0.0f});
                }
                const auto start = std::chrono::steady_clock::now();
                simulation.step();
                times.push_back(std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - start).count());
                collision += simulation.diagnostics().collisionMilliseconds;
                solver += simulation.diagnostics().solverMilliseconds;
            }
            std::sort(times.begin(), times.end());
            double sum = 0.0;
            for (double time : times) sum += time;
            std::cout << "showcase " << (at300Hz ? "300Hz " : "default ") << phase
                      << " workers=" << workers << " mean=" << sum / ticks
                      << " p95=" << times[static_cast<std::size_t>(ticks * 0.95) - 1]
                      << " max=" << times.back() << " collision=" << collision / ticks
                      << " solver=" << solver / ticks << " ms/tick\n";
        };
        const int ticksPerSecond = at300Hz ? 300 : 120;
        measure("startup", ticksPerSecond, false);
        for (int tick = 0; tick < 3 * ticksPerSecond; ++tick) simulation.step();
        measure("player-impact", ticksPerSecond, true);
    }

    Measurement run(bool stacked, unsigned workers, bool simd, bool at300Hz, bool settled) {
        World world;
        VisualScene visual{world};
        physics::Simulation simulation{world, {.gravity = stacked ? glm::vec3{0.0f, -9.81f, 0.0f}
                                                                 : glm::vec3{0.0f},
            .fixedTimeStep = at300Hz ? 1.0f / 300.0f : 1.0f / 120.0f,
            .substeps = at300Hz ? 1u : 8u, .solverIterations = at300Hz ? 8u : 16u,
            .workerCount = workers, .useSimd = simd}};
        std::vector<physics::BodyHandle> handles;
        auto floor = std::make_unique<Part>(Part::Shape::Box, glm::vec3{30.0f, 1.0f, 30.0f});
        floor->setPosition({0.0f, -0.5f, 0.0f});
        world.addChild(std::move(floor));
        for (int stack = 0; stack < 3; ++stack) {
            for (int level = 0; level < 4; ++level) {
                for (int column = 0; column < 2; ++column) {
                    auto brick = std::make_unique<Part>(Part::Shape::Box, glm::vec3{1.0f, 0.5f, 0.65f});
                    brick->setBodyMode(physics::BodyMode::Dynamic);
                    if (stacked) {
                        brick->setPosition({(stack - 1) * 3.2f + (column - 0.5f) * 1.03f,
                                            0.255f + level * 0.51f, -4.0f});
                    } else {
                        brick->setPosition({static_cast<float>(stack * 8 + level * 2 + column) * 2.0f,
                                            4.0f, 0.0f});
                    }
                    Part *part = brick.get();
                    world.addChild(std::move(brick));
                    handles.push_back(simulation.bodyFor(*part).value());
                }
            }
        }
        const int warmup = settled ? (at300Hz ? 1200 : 480) : 30;
        for (int tick = 0; tick < warmup; ++tick)
            simulation.step();
        constexpr int samples = 120;
        Measurement result;
        std::vector<double> timings;
        timings.reserve(samples);
        const auto start = std::chrono::steady_clock::now();
        for (int tick = 0; tick < samples; ++tick) {
            const auto tickStart = std::chrono::steady_clock::now();
            simulation.step();
            timings.push_back(std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - tickStart).count());
            const auto &diagnostics = simulation.diagnostics();
            result.collision += diagnostics.collisionMilliseconds;
            result.solver += diagnostics.solverMilliseconds;
            result.contacts += diagnostics.contactPoints;
        }
        result.elapsed = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count() / samples;
        std::sort(timings.begin(), timings.end());
        result.p95 = timings[static_cast<std::size_t>(samples * 0.95) - 1];
        result.maximum = timings.back();
        result.collision /= samples;
        result.solver /= samples;
        result.contacts /= samples;
        for (const auto handle : handles)
            if (simulation.body(handle)->sleeping) ++result.sleeping;
        return result;
    }
}

int main(int argc, char **argv) {
    std::cout << std::fixed << std::setprecision(3);
    if (argc > 1 && std::string_view{argv[1]} == "impact") {
        for (bool at300Hz : {false, true}) {
            runShowcaseImpact(1, at300Hz);
            runShowcaseImpact(4, at300Hz);
        }
        return 0;
    }
    for (bool at300Hz : {false, true}) {
        for (bool settled : {false, true}) {
            for (unsigned workers : {1u, 4u}) {
                for (bool simd : {false, true}) {
                    const auto sample = run(true, workers, simd, at300Hz, settled);
                    std::cout << (at300Hz ? "300Hz" : "default") << (settled ? " settled" : " warmup")
                              << " workers=" << workers << " simd=" << simd << ": " << sample.elapsed
                              << " ms/tick, p95 " << sample.p95 << " ms, max " << sample.maximum
                              << " ms, collision " << sample.collision << " ms, solver " << sample.solver
                              << " ms, contacts " << sample.contacts << ", sleeping " << sample.sleeping << "/24\n";
                }
            }
        }
    }
}
