#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "engine/core/world/world.hxx"
#include "engine/physics/instances/attachment.hxx"
#include "engine/physics/instances/constraints/ball_socket_constraint.hxx"
#include "engine/physics/instances/constraints/motor_constraint.hxx"
#include "engine/physics/instances/constraints/spring_constraint.hxx"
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

    // Active-ragdoll stress: generic 16-link figures (ball sockets with limits,
    // a driven motor per joint, no-collide markers between near limbs) packed
    // close enough to tangle, with every motor target rewritten every tick the
    // way an animation layer would. Engine defaults: 300 Hz, 8 substeps, 16
    // iterations. Prints the cost per tick and a hash of every link's pose
    // (equal hashes: bit-identical simulation).
    void runFigures(int count, unsigned workers, int ticks) {
        World world;
        VisualScene visual{world};
        physics::Simulation simulation{world, {.workerCount = workers}};
        auto floor = std::make_unique<Part>(Part::Shape::Box, glm::vec3{60.0f, 1.0f, 60.0f});
        floor->setPosition({0.0f, -0.5f, 0.0f});
        world.addChild(std::move(floor));

        struct Link { const char *name; Part::Shape shape; glm::vec3 size; glm::vec3 position; float mass; int parent; glm::vec3 joint; };
        // Parent indices refer to earlier links; joint is the world-space pivot at the origin figure.
        const Link links[] = {
            {"pelvis", Part::Shape::Box, {0.34f, 0.2f, 0.22f}, {0, 1.0f, 0}, 11, -1, {}},
            {"spine", Part::Shape::Box, {0.3f, 0.2f, 0.2f}, {0, 1.22f, 0}, 9, 0, {0, 1.11f, 0}},
            {"chest", Part::Shape::Box, {0.38f, 0.26f, 0.22f}, {0, 1.47f, 0}, 14, 1, {0, 1.33f, 0}},
            {"head", Part::Shape::Ball, {0.24f, 0.24f, 0.24f}, {0, 1.76f, 0}, 5, 2, {0, 1.62f, 0}},
            {"upperArm.L", Part::Shape::Capsule, {0.1f, 0.18f, 0.1f}, {0.27f, 1.43f, 0}, 2.2f, 2, {0.27f, 1.57f, 0}},
            {"lowerArm.L", Part::Shape::Capsule, {0.09f, 0.18f, 0.09f}, {0.27f, 1.15f, 0}, 1.4f, 4, {0.27f, 1.29f, 0}},
            {"hand.L", Part::Shape::Box, {0.08f, 0.14f, 0.05f}, {0.27f, 0.94f, 0}, 0.5f, 5, {0.27f, 1.01f, 0}},
            {"upperArm.R", Part::Shape::Capsule, {0.1f, 0.18f, 0.1f}, {-0.27f, 1.43f, 0}, 2.2f, 2, {-0.27f, 1.57f, 0}},
            {"lowerArm.R", Part::Shape::Capsule, {0.09f, 0.18f, 0.09f}, {-0.27f, 1.15f, 0}, 1.4f, 7, {-0.27f, 1.29f, 0}},
            {"hand.R", Part::Shape::Box, {0.08f, 0.14f, 0.05f}, {-0.27f, 0.94f, 0}, 0.5f, 8, {-0.27f, 1.01f, 0}},
            {"thigh.L", Part::Shape::Capsule, {0.14f, 0.28f, 0.14f}, {0.1f, 0.7f, 0}, 8, 0, {0.1f, 0.9f, 0}},
            {"shin.L", Part::Shape::Capsule, {0.11f, 0.28f, 0.11f}, {0.1f, 0.3f, 0}, 4, 10, {0.1f, 0.5f, 0}},
            {"foot.L", Part::Shape::Box, {0.1f, 0.06f, 0.24f}, {0.1f, 0.04f, 0.05f}, 1, 11, {0.1f, 0.08f, 0}},
            {"thigh.R", Part::Shape::Capsule, {0.14f, 0.28f, 0.14f}, {-0.1f, 0.7f, 0}, 8, 0, {-0.1f, 0.9f, 0}},
            {"shin.R", Part::Shape::Capsule, {0.11f, 0.28f, 0.11f}, {-0.1f, 0.3f, 0}, 4, 13, {-0.1f, 0.5f, 0}},
            {"foot.R", Part::Shape::Box, {0.1f, 0.06f, 0.24f}, {-0.1f, 0.04f, 0.05f}, 1, 14, {-0.1f, 0.08f, 0}},
        };
        constexpr int linkCount = static_cast<int>(sizeof links / sizeof links[0]);
        // Limb pairs close enough to touch that must not collide.
        const std::pair<int, int> markers[] = {
            {0, 2}, {1, 3}, {10, 13}, {11, 14}, {4, 1}, {7, 1}, {10, 1}, {13, 1}, {5, 0}, {8, 0}};

        std::vector<Part *> parts;
        std::vector<MotorConstraint *> motors;
        std::vector<float> phases;
        const int columns = std::max(1, static_cast<int>(std::ceil(std::sqrt(static_cast<float>(count)))));
        for (int figure = 0; figure < count; ++figure) {
            const glm::vec3 origin{(figure % columns - columns * 0.5f) * 0.75f, 0.02f,
                                   (figure / columns - columns * 0.5f) * 0.75f};
            const glm::quat facing = glm::angleAxis(0.7f * static_cast<float>(figure), glm::vec3{0, 1, 0});
            std::vector<Part *> own;
            for (int index = 0; index < linkCount; ++index) {
                const Link &link = links[index];
                auto part = std::make_unique<Part>(link.shape, link.size, link.name);
                part->setBodyMode(physics::BodyMode::Dynamic);
                part->setMass(link.mass);
                part->setPosition(origin + facing * link.position);
                part->setRotation(facing);
                own.push_back(part.get());
                parts.push_back(part.get());
                world.addChild(std::move(part));
            }
            const auto attach = [](Part *part, glm::vec3 worldPoint) {
                auto attachment = std::make_unique<Attachment>();
                attachment->setPosition(glm::conjugate(part->worldPFrame().rotation) *
                                        (worldPoint - part->worldPosition()));
                auto *raw = attachment.get();
                part->addChild(std::move(attachment));
                return raw;
            };
            for (int index = 1; index < linkCount; ++index) {
                const Link &link = links[index];
                const glm::vec3 pivot = origin + facing * link.joint;
                Attachment *a = attach(own[link.parent], pivot);
                Attachment *b = attach(own[index], pivot);
                auto socket = std::make_unique<BallSocketConstraint>();
                socket->setAttachments(a, b);
                socket->setLimits(true, 1.2f, -0.6f, 0.6f);
                world.addChild(std::move(socket));
                auto motor = std::make_unique<MotorConstraint>();
                motor->setAttachments(a, b);
                motor->setResponse(600.0f, 30.0f);
                motor->setLimits(3000.0f, 400.0f);
                motors.push_back(motor.get());
                phases.push_back(0.37f * static_cast<float>(figure) + 0.9f * static_cast<float>(index));
                world.addChild(std::move(motor));
            }
            for (const auto &[first, second] : markers) {
                const glm::vec3 middle = 0.5f * (own[first]->worldPosition() + own[second]->worldPosition());
                auto spring = std::make_unique<SpringConstraint>();
                spring->setAttachments(attach(own[first], middle), attach(own[second], middle));
                spring->setSpring(0.0f, 0.0f, 0.0f, 0.0f);
                world.addChild(std::move(spring));
            }
        }

        std::vector<double> times;
        times.reserve(static_cast<std::size_t>(ticks));
        double physicsTotal = 0.0, collision = 0.0, solver = 0.0, scripted = 0.0;
        std::size_t contacts = 0;
        const float step = simulation.settings().fixedTimeStep;
        for (int tick = 0; tick < ticks; ++tick) {
            const auto start = std::chrono::steady_clock::now();
            // The animation layer: every motor gets a new target every tick.
            const float time = static_cast<float>(tick) * step;
            for (std::size_t index = 0; index < motors.size(); ++index) {
                const float angle = 0.5f * std::sin(2.3f * time + phases[index]);
                motors[index]->setTarget(PFrame{.rotation = glm::angleAxis(angle, glm::normalize(glm::vec3{1, 0.3f, 0.2f}))});
            }
            const auto stepped = std::chrono::steady_clock::now();
            simulation.step();
            const auto end = std::chrono::steady_clock::now();
            times.push_back(std::chrono::duration<double, std::milli>(end - start).count());
            scripted += std::chrono::duration<double, std::milli>(stepped - start).count();
            physicsTotal += simulation.diagnostics().simulationMilliseconds;
            collision += simulation.diagnostics().collisionMilliseconds;
            solver += simulation.diagnostics().solverMilliseconds;
            contacts += simulation.diagnostics().contactPoints;
        }
        std::uint64_t hash = 1469598103934665603ull;
        for (Part *part : parts) {
            const PFrame pose = part->worldPFrame();
            const float values[7]{pose.position.x, pose.position.y, pose.position.z,
                                  pose.rotation.w, pose.rotation.x, pose.rotation.y, pose.rotation.z};
            const auto *bytes = reinterpret_cast<const unsigned char *>(values);
            for (std::size_t index = 0; index < sizeof values; ++index) hash = (hash ^ bytes[index]) * 1099511628211ull;
        }
        double sum = 0.0;
        for (double time : times) sum += time;
        std::sort(times.begin(), times.end());
        const double perTick = 1.0 / ticks;
        std::cout << "figures=" << count << " bodies=" << simulation.bodyCount()
                  << " constraints=" << simulation.diagnostics().activeConstraints << " workers=" << workers
                  << " mean=" << sum * perTick << " p95=" << times[static_cast<std::size_t>(ticks * 0.95) - 1]
                  << " max=" << times.back() << " ms/tick (targets=" << scripted * perTick
                  << " sim=" << physicsTotal * perTick << " collision=" << collision * perTick
                  << " solver=" << solver * perTick << ") contacts/substep="
                  << contacts * perTick / simulation.settings().substeps
                  << " realtime=" << (1000.0 * step) / (sum * perTick) << "x"
                  << " hash=" << std::hex << hash << std::dec << '\n';
    }

    void runStaticWorld(unsigned workers, int ticks) {
        World world;
        VisualScene visual{world};
        constexpr float dt = 1.0f / 120.0f;
        physics::Simulation simulation{world, {.fixedTimeStep = dt, .substeps = 4u,
            .solverIterations = 8u, .workerCount = workers, .useSimd = true}};
        Part *edited = nullptr;
        for (int z = 0; z < 100; ++z) {
            for (int x = 0; x < 100; ++x) {
                auto tile = std::make_unique<Part>(Part::Shape::Box, glm::vec3{2.75f, 0.5f, 2.75f});
                tile->setPosition({x * 3.0f, -0.25f, z * 3.0f});
                if (x == 0 && z == 0) edited = tile.get();
                world.addChild(std::move(tile));
            }
        }
        std::vector<physics::BodyHandle> moving;
        for (int i = 0; i < 100; ++i) {
            auto brick = std::make_unique<Part>(Part::Shape::Box, glm::vec3{1.0f, 1.0f, 1.0f});
            brick->setBodyMode(physics::BodyMode::Dynamic);
            brick->setPosition({(i % 10) * 30.0f, 1.5f + (i % 13) * 0.02f, (i / 10) * 30.0f});
            const auto part = brick.get();
            world.addChild(std::move(brick));
            moving.push_back(simulation.bodyFor(*part).value());
        }
        for (int i = 0; i < 20; ++i)
            simulation.step();
        std::vector<double> times;
        times.reserve(ticks);
        double collision = 0, mean = 0;
        std::size_t pairs = 0, contacts = 0;
        std::uint64_t hash = 14695981039346656037ull;
        for (int i = 0; i < ticks; ++i) {
            if (i == ticks / 3) edited->setPosition({9.0f, -0.25f, 0.0f});
            if (i == ticks * 2 / 3) edited->setPosition({0.0f, -0.25f, 0.0f});
            const auto begin = std::chrono::steady_clock::now();
            simulation.step();
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
            times.push_back(ms);
            mean += ms;
            const auto &diag = simulation.diagnostics();
            collision += diag.collisionMilliseconds;
            pairs += diag.candidatePairs;
            contacts += diag.contactPoints;
            // Hash all dynamic trajectories, not just their last positions.
            for (const auto handle : moving) {
                const auto *body = simulation.body(handle);
                const auto &p = body->worldPose.position;
                const auto &q = body->worldPose.rotation;
                const auto &v = body->linearVelocity;
                const auto &omega = body->angularVelocity;
                const float state[]{p.x,p.y,p.z,q.x,q.y,q.z,q.w,v.x,v.y,v.z,omega.x,omega.y,omega.z};
                const auto *bytes = reinterpret_cast<const unsigned char *>(state);
                for (std::size_t j = 0; j < sizeof state; ++j) hash = (hash ^ bytes[j]) * 1099511628211ull;
            }
        }
        std::sort(times.begin(), times.end());
        std::cout << "static-world statics=10000 moving=100 workers=" << workers << " ticks=" << ticks
                  << " mean=" << mean / ticks << " p95=" << times[static_cast<std::size_t>(ticks * 0.95) - 1]
                  << " collision=" << collision / ticks << " pairs=" << pairs
                  << " contacts=" << contacts << " hash=" << std::hex << hash << std::dec << '\n';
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
    if (argc > 1 && std::string_view{argv[1]} == "static-world") {
        const unsigned workers = argc > 2 ? static_cast<unsigned>(std::stoul(argv[2])) : 4u;
        const int ticks = argc > 3 ? std::stoi(argv[3]) : 240;
        if (ticks < 20) return 2;
        runStaticWorld(workers, ticks);
        return 0;
    }
    if (argc > 1 && std::string_view{argv[1]} == "figures") {
        // PhysicsBenchmark figures [count=4] [workers=1] [ticks=900]
        const int count = argc > 2 ? std::stoi(argv[2]) : 4;
        const unsigned workers = argc > 3 ? static_cast<unsigned>(std::stoul(argv[3])) : 1u;
        const int ticks = argc > 4 ? std::stoi(argv[4]) : 900;
        runFigures(count, workers, ticks);
        return 0;
    }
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
