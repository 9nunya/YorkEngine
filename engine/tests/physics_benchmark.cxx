#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <stdexcept>
#include <exception>

#include "support/bench_features.hxx"
#include "engine/core/world/world.hxx"
#include "engine/physics/instances/physical_instance.hxx"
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
    std::string benchExperiments; // --experiments list (no environment mutation)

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

    // ---- shared harness options -------------------------------------------
    struct Options {
        unsigned seed{7};
        unsigned workers{1};
        std::vector<std::string> positional;
    };

    // One record stream for the whole run. --trace writes it; --expect reads a stream
    // written by another build and stops at the first record that differs. Floats are
    // 32-bit patterns; timings and addresses never appear.
    class Trace {
    public:
        void write(const std::string &path) {
            out_.open(path, std::ios::trunc);
            if (!out_) throw std::runtime_error("cannot write trace " + path);
        }
        void expect(const std::string &path) {
            in_.open(path);
            if (!in_) throw std::runtime_error("cannot read trace " + path);
        }
        [[nodiscard]] bool enabled() const { return out_.is_open() || in_.is_open(); }
        void record(const std::string &line) {
            ++count_;
            if (out_.is_open()) out_ << line << '\n';
            if (in_.is_open()) {
                std::string wanted;
                if (!std::getline(in_, wanted)) wanted = "<end of trace>";
                if (wanted != line)
                    throw std::runtime_error("first difference at record " + std::to_string(count_) +
                                             "\n  expected " + wanted + "\n  got      " + line);
            }
        }
        void finish() {
            if (out_.is_open()) {
                out_.close();
                if (!out_) throw std::runtime_error("trace was not written completely");
            }
            std::string extra;
            if (in_.is_open() && std::getline(in_, extra))
                throw std::runtime_error("trace ends early; expected " + extra);
            if (enabledOnce()) std::cout << "trace records=" << count_ << '\n';
        }
    private:
        [[nodiscard]] bool enabledOnce() const { return count_ != 0; }
        std::ofstream out_;
        std::ifstream in_;
        std::uint64_t count_{0};
    };
    Trace trace;

    // Hashes fields and, when tracing, also spells them out as one record.
    struct Record {
        std::uint64_t &hash;
        std::string text;
        Record(std::uint64_t &hash, const char *tag) : hash{hash} { if (trace.enabled()) text = tag; }
        ~Record() noexcept(false) { if (trace.enabled() && std::uncaught_exceptions() == 0) trace.record(text); }
        Record &add(std::uint64_t value) {
            hash = (hash ^ value) * 1099511628211ull;
            if (trace.enabled()) text += ' ' + std::to_string(value);
            return *this;
        }
        Record &add(float value) {
            std::uint32_t bits;
            std::memcpy(&bits, &value, 4);
            hash = (hash ^ bits) * 1099511628211ull;
            if (trace.enabled()) {
                char digits[12];
                std::snprintf(digits, sizeof digits, " %08x", bits);
                text += digits;
            }
            return *this;
        }
        Record &add(glm::vec3 v) { return add(v.x).add(v.y).add(v.z); }
        Record &add(glm::quat q) { return add(q.w).add(q.x).add(q.y).add(q.z); }
    };
    constexpr std::uint64_t kHashSeed = 14695981039346656037ull;

    // Everything a tick leaves behind, for every body in creation order. Body pointers are
    // taken once up front: Simulation::body would flush queued wakes on every read.
    class TickRecorder {
    public:
        explicit TickRecorder(physics::Simulation &simulation) : simulation_{simulation} {
            if (!trace.enabled()) return;
            const auto log = [this](const char *tag) {
                return [this, tag](const physics::ContactEvent &event) {
                    Record{hash_, tag}.add(event.a.value).add(event.b.value)
                        .add(std::uint64_t{event.colliderA}).add(std::uint64_t{event.colliderB})
                        .add(event.point).add(event.normal);
                };
            };
            begin_ = simulation.ContactBegin.connect(log("begin"));
            persist_ = simulation.ContactPersist.connect(log("persist"));
            end_ = simulation.ContactEnd.connect(log("end"));
        }
        ~TickRecorder() { begin_.disconnect(); persist_.disconnect(); end_.disconnect(); }
        void watch(const PhysicalInstance &instance) {
            const auto handle = simulation_.bodyFor(instance).value();
            bodies_.emplace_back(handle.value, simulation_.body(handle));
        }
        void tick(int index) {
            const auto &d = simulation_.diagnostics();
            Record{stateHash_, "tick"}.add(static_cast<std::uint64_t>(index)).add(std::uint64_t{d.candidatePairs})
                .add(std::uint64_t{d.contactPoints}).add(std::uint64_t{d.activeConstraints})
                .add(std::uint64_t{d.brokenConstraints}).add(d.maxPenetration).add(d.maxAnchorError)
                .add(d.maxAngularError).add(d.maxConstraintForce).add(d.maxConstraintTorque);
            for (const auto &[handle, body] : bodies_)
                Record{stateHash_, "body"}.add(handle).add(body->worldPose.position).add(body->worldPose.rotation)
                    .add(body->linearVelocity).add(body->angularVelocity).add(std::uint64_t{body->sleeping})
                    .add(body->sleepTime).add(std::uint64_t{body->grips.size()});
            // The engine lists these by body address, which differs between processes.
            auto impulses = simulation_.contactImpulses(0.0f);
            std::sort(impulses.begin(), impulses.end(), [](const auto &left, const auto &right) {
                return std::pair{left.a, left.b} < std::pair{right.a, right.b};
            });
            for (const auto &hit : impulses)
                Record{stateHash_, "impulse"}.add(hit.a.value).add(hit.b.value).add(hit.point).add(hit.normal)
                    .add(hit.normalImpulse);
        }
        // Events are compared through the trace only, so tracing never changes this value.
        [[nodiscard]] std::uint64_t hash() const { return stateHash_; }
    private:
        physics::Simulation &simulation_;
        std::vector<std::pair<std::uint64_t, const physics::RigidBody *>> bodies_;
        std::uint64_t stateHash_{kHashSeed};
        std::uint64_t hash_{kHashSeed};
        Event<physics::ContactEvent>::Connection begin_, persist_, end_;
    };

    // Active-ragdoll stress: generic 16-link figures (ball sockets with limits,
    // a driven motor per joint, no-collide markers between near limbs) packed
    // close enough to tangle, with every motor target rewritten every tick the
    // way an animation layer would. Engine defaults: 300 Hz, 8 substeps, 16
    // iterations. Prints the cost per tick and a hash of every link's pose
    // (equal hashes: bit-identical simulation).
    struct FigureOptions {
        float linearCap{3000.0f};
        bool softZones{false};   // alternate active and inactive (zero response) motors
        int editsPerTick{0};     // figures whose every part is re-posed each tick (a ragdoll reset)
        bool playerRig{false};   // 18 links, a drive and a soft-zone motor per socket, pelvis and foot
                                 // anchors on one moving support shared by every rig
        const char *label{"figures"};
    };

    void runFigures(int count, unsigned workers, int ticks, const FigureOptions &figureOptions = {}) {
        World world;
        VisualScene visual{world};
        physics::Simulation simulation{world, {.workerCount = workers}};
#if YORK_BENCH_HAS_EXPERIMENTS
        if (!benchExperiments.empty()) {
            auto settings = simulation.settings();
            settings.experiments = benchExperiments;
            simulation.setSettings(settings);
        }
#endif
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
            {"toe.L", Part::Shape::Box, {0.1f, 0.05f, 0.08f}, {0.1f, 0.04f, 0.22f}, 0.4f, 12, {0.1f, 0.04f, 0.17f}},
            {"toe.R", Part::Shape::Box, {0.1f, 0.05f, 0.08f}, {-0.1f, 0.04f, 0.22f}, 0.4f, 15, {-0.1f, 0.04f, 0.17f}},
        };
        const int linkCount = figureOptions.playerRig ? 18 : 16;
        // Limb pairs close enough to touch that must not collide.
        const std::pair<int, int> markers[] = {
            {0, 2}, {1, 3}, {10, 13}, {11, 14}, {4, 1}, {7, 1}, {10, 1}, {13, 1}, {5, 0}, {8, 0}};

        std::vector<Part *> parts;
        std::vector<MotorConstraint *> motors;
        std::vector<float> phases;
        const auto attach = [](Part *part, glm::vec3 worldPoint) {
            auto attachment = std::make_unique<Attachment>();
            attachment->setPosition(glm::conjugate(part->worldPFrame().rotation) *
                                    (worldPoint - part->worldPosition()));
            auto *raw = attachment.get();
            part->addChild(std::move(attachment));
            return raw;
        };
        const auto drive = [&](Attachment *a, Attachment *b, float stiffness, float damping, float force, float torque) {
            auto motor = std::make_unique<MotorConstraint>();
            motor->setAttachments(a, b);
            motor->setResponse(stiffness, damping);
            motor->setLimits(force, torque);
            auto *raw = motor.get();
            world.addChild(std::move(motor));
            return raw;
        };
        Part *support = nullptr;
        if (figureOptions.playerRig) {
            auto platform = std::make_unique<Part>(Part::Shape::Box, glm::vec3{0.2f, 0.2f, 0.2f});
            platform->setBodyMode(physics::BodyMode::Kinematic);
            platform->setPosition({0.0f, -3.0f, 0.0f});
            support = platform.get();
            world.addChild(std::move(platform));
        }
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
                const bool inactive = figureOptions.softZones && (index % 2 == 0);
                motor->setResponse(inactive ? 0.0f : 600.0f, inactive ? 0.0f : 30.0f);
                motor->setLimits(figureOptions.linearCap, 400.0f);
                motors.push_back(motor.get());
                phases.push_back(0.37f * static_cast<float>(figure) + 0.9f * static_cast<float>(index));
                world.addChild(std::move(motor));
                // The second motor of the pair: a soft zone, idle on every other joint.
                if (figureOptions.playerRig) {
                    const bool idle = index % 2 == 1;
                    (void)drive(a, b, idle ? 0.0f : 80.0f, idle ? 0.0f : 4.0f, 0.0f, 60.0f);
                }
            }
            if (support != nullptr)
                for (const int planted : {0, 12, 15}) {
                    const glm::vec3 at = own[static_cast<std::size_t>(planted)]->worldPosition();
                    (void)drive(attach(support, at), attach(own[static_cast<std::size_t>(planted)], at),
                                900.0f, 60.0f, 600.0f, 120.0f);
                }
            for (const auto &[first, second] : markers) {
                const glm::vec3 middle = 0.5f * (own[first]->worldPosition() + own[second]->worldPosition());
                auto spring = std::make_unique<SpringConstraint>();
                spring->setAttachments(attach(own[first], middle), attach(own[second], middle));
                spring->setSpring(0.0f, 0.0f, 0.0f, 0.0f);
                world.addChild(std::move(spring));
            }
        }

        TickRecorder recorder{simulation};
        for (const Part *part : parts) recorder.watch(*part);
        const auto supportBody = support ? simulation.bodyFor(*support) : std::nullopt;
        std::size_t linearSolves = 0, angularSolves = 0;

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
            // World edits: re-pose whole figures at their own place, as a reset script would.
            for (int edit = 0; edit < figureOptions.editsPerTick; ++edit) {
                const int figure = (tick * figureOptions.editsPerTick + edit) % count;
                for (int index = 0; index < linkCount; ++index) {
                    Part *part = parts[static_cast<std::size_t>(figure * linkCount + index)];
                    part->setPosition(part->worldPosition() + glm::vec3{0.0f, 1e-4f * std::sin(static_cast<float>(tick)), 0.0f});
                }
            }
            if (supportBody)
                simulation.setKinematicTarget(*supportBody,
                    PFrame{.position = {0.05f * std::sin(1.7f * time), -3.0f, 0.05f * std::cos(1.3f * time)}});
            const auto stepped = std::chrono::steady_clock::now();
            simulation.step();
            const auto end = std::chrono::steady_clock::now();
            recorder.tick(tick);
#if YORK_BENCH_HAS_EXPERIMENTS
            linearSolves += simulation.diagnostics().motorLinearSolves;
            angularSolves += simulation.diagnostics().motorAngularSolves;
#endif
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
        std::cout << figureOptions.label << "=" << count << " bodies=" << simulation.bodyCount()
                  << " constraints=" << simulation.diagnostics().activeConstraints << " workers=" << workers
                  << " mean=" << sum * perTick << " p95=" << times[static_cast<std::size_t>(ticks * 0.95) - 1]
                  << " max=" << times.back() << " ms/tick (targets=" << scripted * perTick
                  << " sim=" << physicsTotal * perTick << " collision=" << collision * perTick
                  << " solver=" << solver * perTick << ") contacts/substep="
                  << contacts * perTick / simulation.settings().substeps
                  << " realtime=" << (1000.0 * step) / (sum * perTick) << "x"
                  << " pose=" << std::hex << hash << " hash=" << recorder.hash() << std::dec << '\n';
#if YORK_BENCH_HAS_EXPERIMENTS
        std::cout << "  motors=" << simulation.diagnostics().activeConstraints << " constraints, linearSolves/tick="
                  << linearSolves * perTick << " angularSolves/tick=" << angularSolves * perTick << '\n';
        if (!benchExperiments.empty()) std::cout << "  experiments=" << benchExperiments << ' ' << yorkBenchExperimentReport() << '\n';
#endif
    }


    glm::vec3 randomDirection(std::mt19937 &rng) {
        std::uniform_real_distribution<float> uniform{-1.0f, 1.0f};
        for (;;) {
            const glm::vec3 v{uniform(rng), uniform(rng), uniform(rng)};
            if (glm::dot(v, v) > 1e-3f) return glm::normalize(v);
        }
    }

    // 17 asymmetric, offset hulls of 4-26 points per rig (like the 26-direction
    // bone extraction) plus one primitive, laid out like a standing figure.
    std::vector<physics::Collider> boneHullColliders(std::mt19937 &rng) {
        std::uniform_real_distribution<float> uniform{-1.0f, 1.0f};
        std::vector<physics::Collider> colliders;
        for (int bone = 0; bone < 17; ++bone) {
            physics::Shapes::ConvexHull hull;
            const int count = 4 + static_cast<int>(rng() % 23u);
            const glm::vec3 offset{uniform(rng) * 0.03f, uniform(rng) * 0.03f, uniform(rng) * 0.03f};
            for (int i = 0; i < count; ++i)
                hull.points.push_back(offset + randomDirection(rng) * (0.04f + 0.05f * (uniform(rng) + 1.0f) * 0.5f) +
                                      glm::vec3{0.0f, uniform(rng) * 0.12f, 0.0f});
            physics::Collider collider;
            collider.geometry = std::move(hull);
            collider.filter.group = 1u;
            colliders.push_back(std::move(collider));
        }
        return colliders;
    }

    // Replays near, far, floor and tangent rays and sphere sweeps against rigs
    // of hull bodies. Prints per-query cost and a checksum of every result so
    // two builds can be compared for identical answers.
    void runQueries(int rigCount, const Options &options) {
        World world;
        VisualScene visual{world};
        physics::Simulation simulation{world, {.workerCount = options.workers}};
        std::mt19937 rng{options.seed};
        auto floor = std::make_unique<Part>(Part::Shape::Box, glm::vec3{80.0f, 1.0f, 80.0f});
        floor->setPosition({0.0f, -0.5f, 0.0f});
        world.addChild(std::move(floor));
        std::vector<glm::vec3> centers;
        std::vector<PhysicalInstance *> bodies;
        for (int rig = 0; rig < rigCount; ++rig) {
            const glm::vec3 center{static_cast<float>(rig % 8) * 1.4f - 5.0f, 0.0f, static_cast<float>(rig / 8) * 1.4f - 5.0f};
            centers.push_back(center);
            auto colliders = boneHullColliders(rng);
            for (std::size_t bone = 0; bone < colliders.size(); ++bone) {
                auto part = std::make_unique<PhysicalInstance>();
                part->setColliders({colliders[bone]});
                part->setBodyMode(physics::BodyMode::Kinematic);
                part->setCollisionGroup(static_cast<std::uint32_t>(rig + 1));
                part->setPosition(center + glm::vec3{0.0f, 0.1f + 0.1f * static_cast<float>(bone), 0.0f});
                bodies.push_back(part.get());
                world.addChild(std::move(part));
            }
            auto primitive = std::make_unique<PhysicalInstance>();
            primitive->setColliders({physics::Collider{.geometry = physics::Shapes::Capsule{0.12f, 0.5f}}});
            primitive->setBodyMode(physics::BodyMode::Kinematic);
            primitive->setPosition(center + glm::vec3{0.0f, 0.9f, 0.0f});
            world.addChild(std::move(primitive));
        }
        simulation.step();
        // Query set: per rig, near rays through the rig, far rays, floor
        // rays under it, tangents, and sphere sweeps.
        struct Query { glm::vec3 origin, direction; float distance, radius; };
        constexpr int kClasses = 6;
        const char *const classNames[kClasses] = {"near", "far", "floor", "tangent", "sweep-near", "sweep-down"};
        std::vector<Query> queries;
        std::uniform_real_distribution<float> uniform{-1.0f, 1.0f};
        for (const glm::vec3 &center : centers) {
            for (int i = 0; i < 12; ++i) {
                const glm::vec3 target = center + glm::vec3{uniform(rng) * 0.15f, 0.2f + (uniform(rng) + 1.0f) * 0.8f, uniform(rng) * 0.15f};
                const glm::vec3 direction = randomDirection(rng);
                queries.push_back({target - direction * 1.2f, direction, 2.0f, 0.0f});               // near
                queries.push_back({target + glm::vec3{8.0f, 0.0f, 0.0f}, -glm::vec3{1, 0, 0}, 3.0f, 0.0f}); // far miss
                queries.push_back({{center.x + uniform(rng) * 0.2f, 1.5f, center.z + uniform(rng) * 0.2f}, {0, -1, 0}, 3.0f, 0.0f}); // floor
                queries.push_back({center + glm::vec3{0.13f, 0.0f, 0.0f}, {0, 1, 0}, 2.0f, 0.0f});  // tangent-ish
                queries.push_back({target - direction * 1.2f, direction, 2.0f, 0.06f});             // sweep near
                queries.push_back({center + glm::vec3{0.0f, 1.5f, 0.0f}, {0, -1, 0}, 3.0f, 0.1f});  // sweep down
            }
        }
        // Keep one pass short enough for the slow reference path on 64 rigs: at most 16
        // queries of each class, spread evenly over the rigs.
        std::vector<Query> classes[kClasses];
        for (std::size_t at = 0; at < queries.size(); ++at) classes[at % kClasses].push_back(queries[at]);
        for (auto &group : classes) {
            constexpr std::size_t kept = 16;
            if (group.size() <= kept) continue;
            std::vector<Query> sampled;
            for (std::size_t i = 0; i < kept; ++i) sampled.push_back(group[i * group.size() / kept]);
            group = std::move(sampled);
        }
        const physics::QueryFilter filter;
        const auto ask = [&](const Query &query) {
            return query.radius == 0.0f
                ? simulation.rayCast(query.origin, query.direction, query.distance, filter)
                : simulation.sweepSphere(query.origin, query.radius, query.direction, query.distance, filter);
        };
        // First pass: cold (cooks lazily) and recorded.
        std::uint64_t hash = kHashSeed;
        for (int kind = 0; kind < kClasses; ++kind)
            for (const Query &query : classes[kind]) {
                const auto hit = ask(query);
                Record record{hash, classNames[kind]};
                record.add(std::uint64_t{hit.has_value()});
                if (hit) record.add(hit->body.value).add(std::uint64_t{hit->colliderIndex}).add(hit->distance)
                               .add(hit->point).add(hit->normal);
            }
        std::cout << "queries rigs=" << rigCount << " seed=" << options.seed << " us/query:";
        double total = 0.0;
        std::size_t asked = 0;
        for (int kind = 0; kind < kClasses; ++kind) {
            // Median of five chunks; each repeats the class until it has run for 40 ms.
            std::vector<double> times;
            for (int round = 0; round < 5; ++round) {
                std::size_t passes = 0;
                const auto begin = std::chrono::steady_clock::now();
                do {
                    for (const Query &query : classes[kind]) (void)ask(query);
                    ++passes;
                } while (std::chrono::steady_clock::now() - begin < std::chrono::milliseconds{40});
                times.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - begin).count() /
                                static_cast<double>(passes * classes[kind].size()));
            }
            std::sort(times.begin(), times.end());
            std::cout << ' ' << classNames[kind] << '(' << classes[kind].size() << ")=" << times[2];
            total += times[2] * static_cast<double>(classes[kind].size());
            asked += classes[kind].size();
        }
        std::cout << " mixed=" << total / static_cast<double>(asked) << " hash=" << std::hex << hash << std::dec << '\n';
#if YORK_BENCH_HAS_COUNTERS
        std::cout << "  " << YORK_BENCH_COUNTER_REPORT << '\n';
#endif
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
        TickRecorder recorder{simulation};
        for (int i = 0; i < 100; ++i) {
            auto brick = std::make_unique<Part>(Part::Shape::Box, glm::vec3{1.0f, 1.0f, 1.0f});
            brick->setBodyMode(physics::BodyMode::Dynamic);
            brick->setPosition({(i % 10) * 30.0f, 1.5f + (i % 13) * 0.02f, (i / 10) * 30.0f});
            const auto part = brick.get();
            world.addChild(std::move(brick));
            moving.push_back(simulation.bodyFor(*part).value());
            recorder.watch(*part);
        }
        for (int i = 0; i < 20; ++i)
            simulation.step();
        std::vector<double> times;
        times.reserve(ticks);
        double collision = 0, mean = 0;
        std::size_t pairs = 0, contacts = 0;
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
            recorder.tick(i);
        }
        std::sort(times.begin(), times.end());
        std::cout << "static-world statics=10000 moving=100 workers=" << workers << " ticks=" << ticks
                  << " mean=" << mean / ticks << " p95=" << times[static_cast<std::size_t>(ticks * 0.95) - 1]
                  << " collision=" << collision / ticks << " pairs=" << pairs
                  << " max=" << times.back()
                  << " contacts=" << contacts << " hash=" << std::hex << recorder.hash() << std::dec << '\n';
    }

    // Equal-distance hits inside one body: the collider reported must be the one the
    // authored child order picks, whatever collision groups the children are in.
    void runTies() {
        World world;
        VisualScene visual{world};
        physics::Simulation simulation{world, {}};
        const auto compound = [&](std::initializer_list<std::uint32_t> groups, glm::vec3 position, physics::BodyMode mode) {
            std::vector<physics::Collider> colliders;
            for (const std::uint32_t group : groups) {
                physics::Collider collider;
                collider.geometry = physics::Shapes::Sphere{0.5f};
                collider.filter.group = group;
                colliders.push_back(collider);
            }
            auto body = std::make_unique<PhysicalInstance>();
            body->setColliders(colliders);
            body->setBodyMode(mode);
            body->setPosition(position);
            auto *raw = body.get();
            world.addChild(std::move(body));
            return raw;
        };
        using Mode = physics::BodyMode;
        (void)compound({5}, {0, 0, 0}, Mode::Kinematic); // makes group 5 older than the bodies below
        (void)compound({1, 2, 1}, {10, 0, 0}, Mode::Kinematic);
        (void)compound({0, 5, 0}, {20, 0, 0}, Mode::Kinematic);
        (void)compound({5, 0}, {30, 0, 0}, Mode::Dynamic);
        (void)compound({7, 7, 8}, {40, 0, 0}, Mode::Dynamic);
        (void)compound({3, 4, 3}, {50, 0, 0}, Mode::Static);
        auto *moved = compound({3, 4, 3}, {60, 5, 0}, Mode::Static);
        // Two bodies at one place: the lower body handle wins.
        (void)compound({2, 1}, {70, 0, 0}, Mode::Kinematic);
        (void)compound({1, 2}, {70, 0, 0}, Mode::Kinematic);
        moved->setPosition({60, 0, 0});
        std::uint64_t hash = kHashSeed;
        for (const std::uint32_t ignoreGroup : {0u, 1u, 3u, 5u})
            for (int at = 0; at <= 7; ++at)
                for (const float radius : {0.0f, 0.25f}) {
                    const glm::vec3 origin{10.0f * static_cast<float>(at), 0.0f, -4.0f};
                    const physics::QueryFilter filter{.ignoreGroup = ignoreGroup};
                    const auto hit = radius == 0.0f ? simulation.rayCast(origin, {0, 0, 1}, 8.0f, filter)
                                                    : simulation.sweepSphere(origin, radius, {0, 0, 1}, 8.0f, filter);
                    Record record{hash, radius == 0.0f ? "ray" : "sweep"};
                    record.add(std::uint64_t{ignoreGroup}).add(static_cast<std::uint64_t>(at));
                    if (hit) record.add(hit->body.value).add(std::uint64_t{hit->colliderIndex}).add(hit->distance);
                    if (ignoreGroup == 0)
                        std::cout << (radius == 0.0f ? "ray" : "sweep") << " x=" << origin.x << " body="
                                  << (hit ? hit->body.value : 0) << " collider=" << (hit ? hit->colliderIndex : 0) << '\n';
                }
        std::cout << "ties hash=" << std::hex << hash << std::dec << '\n';
    }

    // One moving kinematic body wakes a sleeping line of `count`, joined by sockets or just
    // touching. Bodies and joints are created far end first, the worst order for a wake that
    // repeats passes over its edges. Prints the cost of the tick that wakes the line.
    void runWakes(int count, bool jointed, unsigned workers) {
        std::vector<double> times;
        std::uint64_t hash = 0;
        std::size_t woken = 0;
        for (int repeat = 0; repeat < 5; ++repeat) {
            World world;
            VisualScene visual{world};
            physics::Simulation simulation{world, {.gravity = glm::vec3{0.0f}, .workerCount = workers}};
            TickRecorder recorder{simulation};
            std::vector<Part *> line(static_cast<std::size_t>(count) + 1);
            for (int at = count; at >= 0; --at) {
                auto part = std::make_unique<Part>(Part::Shape::Box, glm::vec3{1.0f});
                part->setBodyMode(at == 0 ? physics::BodyMode::Kinematic : physics::BodyMode::Dynamic);
                part->setPosition({static_cast<float>(at) * (jointed ? 1.5f : 0.999f), 0.0f, 0.0f});
                line[static_cast<std::size_t>(at)] = part.get();
                world.addChild(std::move(part));
            }
            if (jointed)
                for (int at = count; at > 0; --at) {
                    Attachment *ends[2];
                    for (int side = 0; side < 2; ++side) {
                        auto attachment = std::make_unique<Attachment>();
                        attachment->setPosition({side == 0 ? 0.75f : -0.75f, 0.0f, 0.0f});
                        ends[side] = attachment.get();
                        line[static_cast<std::size_t>(at - 1 + side)]->addChild(std::move(attachment));
                    }
                    auto socket = std::make_unique<BallSocketConstraint>();
                    socket->setAttachments(ends[0], ends[1]);
                    world.addChild(std::move(socket));
                }
            for (const Part *part : line) recorder.watch(*part);
            const auto asleep = [&] {
                std::size_t total = 0;
                for (int at = 1; at <= count; ++at)
                    total += simulation.body(simulation.bodyFor(*line[static_cast<std::size_t>(at)]).value())->sleeping;
                return total;
            };
            for (int tick = 0; tick < 400 && asleep() != static_cast<std::size_t>(count); ++tick) simulation.step();
            if (asleep() != static_cast<std::size_t>(count)) throw std::runtime_error("the wake line never fell asleep");
            const auto anchor = simulation.bodyFor(*line[0]).value();
            simulation.setKinematicTarget(anchor, PFrame{.position = {0.0f, 0.001f, 0.0f}});
            const auto begin = std::chrono::steady_clock::now();
            simulation.step();
            times.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count());
            recorder.tick(0);
            woken = static_cast<std::size_t>(count) - asleep();
            for (int tick = 1; tick < 20; ++tick) { simulation.step(); recorder.tick(tick); }
            hash = recorder.hash();
        }
        std::sort(times.begin(), times.end());
        std::cout << "wakes " << (jointed ? "joints" : "contacts") << '=' << count << " workers=" << workers
                  << " woken=" << woken << " wake-tick=" << times[2] << " ms hash=" << std::hex << hash << std::dec << '\n';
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

namespace {
    unsigned number(const std::string &text, const char *what) {
        std::size_t used = 0;
        unsigned long value = 0;
        try { value = std::stoul(text, &used); } catch (const std::exception &) { used = 0; }
        if (used == 0 || used != text.size()) throw std::invalid_argument(std::string{what} + " is not a number: " + text);
        return static_cast<unsigned>(value);
    }

    void runSuite() {
        for (bool at300Hz : {false, true})
            for (bool settled : {false, true})
                for (unsigned workers : {1u, 4u})
                    for (bool simd : {false, true}) {
                        const auto sample = run(true, workers, simd, at300Hz, settled);
                        std::cout << (at300Hz ? "300Hz" : "default") << (settled ? " settled" : " warmup")
                                  << " workers=" << workers << " simd=" << simd << ": " << sample.elapsed
                                  << " ms/tick, p95 " << sample.p95 << " ms, max " << sample.maximum
                                  << " ms, collision " << sample.collision << " ms, solver " << sample.solver
                                  << " ms, contacts " << sample.contacts << ", sleeping " << sample.sleeping << "/24\n";
                    }
    }

    // PhysicsBenchmark [mode] [positional...] [--seed N] [--workers N] [--experiments LIST]
    //                  [--trace FILE | --expect FILE]
    //   figures [count=4] [workers=1] [ticks=900]   static-world [workers=4] [ticks=240]
    //   rigged   world-edits   queries   ties   wakes   impact   (no mode: brick stacks)
    // A flag the mode does not use is an error: a run never measures something other than asked.
    int runMain(int argc, char **argv) {
        Options options;
        std::vector<std::string> given;
        for (int i = 1; i < argc; ++i) {
            const std::string arg{argv[i]};
            if (!arg.starts_with("--")) {
                options.positional.push_back(arg);
                continue;
            }
            if (i + 1 >= argc) throw std::invalid_argument(arg + " needs a value");
            const std::string value{argv[++i]};
            if (arg == "--seed") options.seed = number(value, "--seed");
            else if (arg == "--workers") options.workers = number(value, "--workers");
            else if (arg == "--experiments") benchExperiments = value;
            else if (arg == "--trace") trace.write(value);
            else if (arg == "--expect") trace.expect(value);
            else throw std::invalid_argument("unknown option " + arg);
            given.push_back(arg);
        }
        const std::string mode = options.positional.empty() ? "" : options.positional.front();
        const auto has = [&](const char *flag) { return std::find(given.begin(), given.end(), flag) != given.end(); };
        const auto accept = [&](std::size_t positionals, std::initializer_list<const char *> flags) {
            if (options.positional.size() > positionals + 1)
                throw std::invalid_argument("unexpected argument " + options.positional[positionals + 1]);
            for (const std::string &flag : given)
                if (std::find(flags.begin(), flags.end(), flag) == flags.end())
                    throw std::invalid_argument("mode '" + mode + "' does not use " + flag);
        };
        const auto positional = [&](std::size_t at, unsigned fallback) {
            return at < options.positional.size() ? number(options.positional[at], "argument") : fallback;
        };
#if !YORK_BENCH_HAS_EXPERIMENTS
        if (!benchExperiments.empty()) throw std::invalid_argument("this build has no experiments");
#endif
        if (mode == "figures" || mode == "static-world") {
            const std::size_t workersAt = mode == "figures" ? 2 : 1;
            if (has("--workers") && options.positional.size() > workersAt)
                throw std::invalid_argument("workers given twice");
            const unsigned workers = has("--workers") ? options.workers : positional(workersAt, mode == "figures" ? 1 : 4);
            const int ticks = static_cast<int>(positional(workersAt + 1, mode == "figures" ? 900 : 240));
            if (ticks < 20) throw std::invalid_argument("at least 20 ticks are needed");
            if (mode == "figures") {
                accept(3, {"--workers", "--experiments", "--trace", "--expect"});
                runFigures(static_cast<int>(positional(1, 4)), workers, ticks);
            } else {
                accept(2, {"--workers", "--trace", "--expect"});
                runStaticWorld(workers, ticks);
            }
        } else if (mode == "rigged") {
            // Run with YORK_PHYSICS_SUBSTEPS=4 to match the player.
            accept(0, {"--workers", "--experiments", "--trace", "--expect"});
            for (int rigs : {1, 7, 64})
                runFigures(rigs, options.workers, rigs == 64 ? 420 : 1200,
                           {.linearCap = 0.0f, .softZones = true, .playerRig = true, .label = "rigged"});
        } else if (mode == "world-edits") {
            // Whole-figure re-poses every tick (4 per tick), the load of ragdoll resets and teleports.
            accept(0, {"--workers", "--experiments", "--trace", "--expect"});
            for (int rigs : {7, 64})
                runFigures(rigs, options.workers, rigs == 64 ? 420 : 1200,
                           {.linearCap = 0.0f, .softZones = true, .editsPerTick = 4, .label = "world-edits"});
        } else if (mode == "queries") {
            accept(0, {"--seed", "--workers", "--trace", "--expect"});
            for (int rigs : {1, 7, 64}) runQueries(rigs, options);
        } else if (mode == "ties") {
            accept(0, {"--trace", "--expect"});
            runTies();
        } else if (mode == "wakes") {
            accept(0, {"--workers", "--trace", "--expect"});
            for (const bool jointed : {true, false})
                for (const int count : {16, 128, 1024}) runWakes(count, jointed, options.workers);
        } else if (mode == "impact") {
            accept(0, {});
            for (bool at300Hz : {false, true})
                for (unsigned workers : {1u, 4u}) runShowcaseImpact(workers, at300Hz);
        } else if (mode.empty()) {
            accept(0, {});
            runSuite();
        } else {
            throw std::invalid_argument("unknown mode " + mode);
        }
        trace.finish();
        return 0;
    }
}

int main(int argc, char **argv) {
    std::cout << std::fixed << std::setprecision(3);
    try {
        return runMain(argc, argv);
    } catch (const std::exception &error) {
        std::cerr << "PhysicsBenchmark: " << error.what() << '\n';
        return 1;
    }
}
