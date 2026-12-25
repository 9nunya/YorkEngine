// solveMuscles: what the motors are told, checked against hand-worked cases,
// and that rigs solved side by side give exactly what they give alone.
//   MusclesTest --bench   also prints what a figure costs
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>

#include "engine/core/world/world.hxx"
#include "engine/physics/detail/workers.hxx"
#include "engine/physics/instances/attachment.hxx"
#include "engine/physics/instances/constraints/ball_socket_constraint.hxx"
#include "engine/physics/instances/constraints/motor_constraint.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/render/part_instance.hxx"
#include "engine/physics/muscles.hxx"

namespace {
    using namespace york::engine::physics;

    void check(const bool condition, const std::string &message) {
        if (!condition) throw std::runtime_error(message);
    }
    bool near(const double a, const double b, const double by) { return std::abs(a - b) <= by; }

    // An arm held out along X from a fixed post, hinged at the origin.
    MuscleRig arm() {
        MuscleRig rig;
        rig.bones = {{.mass = 1.0, .dynamic = false}, {.mass = 2.0, .inertia = {0.02f, 0.02f, 0.02f}, .position = {0.3f, 0.0f, 0.0f}}};
        MuscleJoint joint;
        joint.child = 1;
        joint.carried = {1};
        joint.stiffness = 100.0;
        joint.damping = 1.0;
        joint.limit = {.lower = -1.0, .upper = 1.0, .lowerZone = 0.2, .upperZone = 0.2, .swing = 1.0, .swingZone = 0.2,
                       .strength = 50.0, .damping = 4.0};
        rig.joints = {joint};
        rig.compensate = false;
        return rig;
    }
    glm::quat about(const glm::vec3 axis, const float angle) { return glm::angleAxis(angle, axis); }

    void cases() {
        constexpr glm::vec3 gravity{0.0f, -9.81f, 0.0f};
        // Holding up 2 kg at 0.3 m takes 5.886 N m about +Z: led by that over the stiffness.
        MuscleRig rig = arm();
        solveMuscles(rig, gravity);
        const auto &joint = rig.joints[0];
        check(near(2.0 * std::atan2(joint.muscle.target.z, joint.muscle.target.w), 0.05886, 1e-5), "gravity lead");
        check(joint.zone.stiffness == 0.0f && joint.zone.damping == 0.0f, "no zone in the open range");

        // A torque that is asked for replaces the load.
        rig = arm();
        rig.joints[0].torque = glm::vec3{0.0f, 10.0f, 0.0f};
        solveMuscles(rig, gravity);
        check(near(2.0 * std::atan2(rig.joints[0].muscle.target.y, rig.joints[0].muscle.target.w), 0.1, 1e-5), "asked torque");

        // Making up for softening: 1 + (damping + k h) h / I of it.
        rig = arm();
        rig.compensate = true;
        rig.substep = 0.001;
        rig.joints[0].torque = glm::vec3{0.0f, 10.0f, 0.0f};
        solveMuscles(rig, gravity);
        check(near(2.0 * std::atan2(rig.joints[0].muscle.target.y, rig.joints[0].muscle.target.w), 0.1 * (1.0 + 1.1 * 0.001 / 0.02), 1e-5),
              "compensated torque");

        // The damping cap: softest I / h - k h.
        rig = arm();
        rig.compensate = true;
        rig.substep = 0.001;
        rig.joints[0].damping = 1000.0;
        solveMuscles(rig, gravity);
        check(near(rig.joints[0].damped, 3.0 * 0.02 / 0.001 - 0.1, 1e-4), "damping cap");

        // Given way: softer by the yield, damped by its root.
        rig = arm();
        rig.joints[0].yield = 0.75;
        solveMuscles(rig, gravity);
        check(near(rig.joints[0].muscle.stiffness, 25.0, 1e-5) && near(rig.joints[0].muscle.damping, 0.5, 1e-6), "yield");

        // Bent half way into the upper zone: half the strength over its width, back to the edge at 0.8.
        rig = arm();
        rig.bones[1].rotation = about({1.0f, 0.0f, 0.0f}, 0.9f);
        solveMuscles(rig, gravity);
        check(near(rig.joints[0].zone.stiffness, 50.0 * 0.5 / 0.2, 1e-3) && near(rig.joints[0].zone.damping, 2.0, 1e-5), "zone strength");
        check(near(2.0 * std::atan2(rig.joints[0].zone.target.x, rig.joints[0].zone.target.w), 0.8, 1e-5), "zone edge");

        // A target inside the zone moves its edge out of the way.
        rig.joints[0].target = about({1.0f, 0.0f, 0.0f}, 0.95f);
        solveMuscles(rig, gravity);
        check(rig.joints[0].zone.stiffness == 0.0f, "zone retreats from the target");

        // Swung 0.9 across the bend, half way into the swing zone.
        rig = arm();
        rig.bones[1].rotation = about({0.0f, 1.0f, 0.0f}, 0.9f);
        solveMuscles(rig, gravity);
        check(near(rig.joints[0].zone.stiffness, 125.0, 1e-3), "swing zone");
        check(near(2.0 * std::atan2(rig.joints[0].zone.target.y, rig.joints[0].zone.target.w), 0.8, 1e-5), "swing edge");

        // A goal is come to evenly over its ticks, exactly at the end, and then held.
        rig = arm();
        rig.joints[0].goal = about({1.0f, 0.0f, 0.0f}, 0.8f);
        rig.joints[0].goalTicks = 4;
        for (int tick = 1; tick <= 6; ++tick) {
            solveMuscles(rig, gravity);
            const auto &target = rig.joints[0].target;
            check(near(2.0 * std::atan2(target.x, target.w), 0.2 * std::min(tick, 4), 1e-5), "goal share");
        }
        check(rig.joints[0].target == rig.joints[0].goal && rig.joints[0].goalTicks == 0, "goal reached exactly");
        // A new goal starts from where the last one had got to, the short way round.
        rig.joints[0].goal = -about({1.0f, 0.0f, 0.0f}, 0.4f);
        rig.joints[0].goalTicks = 2;
        solveMuscles(rig, gravity);
        const glm::quat half = rig.joints[0].target;
        check(near(std::abs(glm::dot(half, about({1.0f, 0.0f, 0.0f}, 0.6f))), 1.0, 1e-6), "goal the short way");

        // Spin: 1 - e^-1 of the way in 1 / rate seconds, half of that held by half.
        MuscleBone bone;
        bone.spin = {2.0f, 0.0f, 0.0f};
        bone.spinRate = 250.0;
        bone.spinHold = 0.5;
        check(near(drawnSpin(bone, {0.0f, 1.0f, 0.0f}, 1.0 / 250.0).x, 0.632121, 1e-5) &&
              near(drawnSpin(bone, {0.0f, 1.0f, 0.0f}, 1.0 / 250.0).y, 0.683940, 1e-5), "drawn spin");
        bone.spinHold = 0.0;
        check(drawnSpin(bone, {0.0f, 1.0f, 0.0f}, 1.0) == glm::vec3(0.0f, 1.0f, 0.0f), "spin not held");

        // Inactive joints are left alone.
        rig = arm();
        rig.joints[0].active = false;
        solveMuscles(rig, gravity);
        check(rig.joints[0].muscle.stiffness == 0.0f, "inactive joint");
    }

    // Driven by the simulation: an arm on a post is held level against gravity,
    // the same on any number of workers, and falls once the muscles are off.
    float held(const unsigned workerCount, const bool enabled) {
        using namespace york::engine;
        World world;
        Simulation simulation{world, {.workerCount = workerCount}};
        std::vector<PhysicalInstance *> hands;
        for (int k = 0; k < 4; ++k) {
            const auto part = [&](const glm::vec3 at, const BodyMode mode) {
                auto made = std::make_unique<Part>();
                Part *raw = made.get();
                raw->setSize({0.4f, 0.1f, 0.1f});
                raw->setLocalPFrame(PFrame{at});
                raw->setBodyMode(mode);
                world.addChild(std::move(made));
                return raw;
            };
            const float z = 2.0f * static_cast<float>(k);
            Part *post = part({0.0f, 2.0f, z}, BodyMode::Static), *hand = part({0.5f, 2.0f, z}, BodyMode::Dynamic);
            hand->setMass(2.0f);
            const auto attach = [](Part *to, const glm::vec3 at) {
                auto made = std::make_unique<Attachment>();
                Attachment *raw = made.get();
                raw->setLocalPFrame(PFrame{at});
                to->addChild(std::move(made));
                return raw;
            };
            Attachment *a = attach(post, {0.25f, 0.0f, 0.0f}), *b = attach(hand, {-0.25f, 0.0f, 0.0f});
            const auto join = [&](auto made) {
                auto *raw = made.get();
                raw->setAttachments(a, b);
                world.addChild(std::move(made));
                return raw;
            };
            join(std::make_unique<BallSocketConstraint>());
            MotorConstraint *muscle = join(std::make_unique<MotorConstraint>()), *zone = join(std::make_unique<MotorConstraint>());
            for (MotorConstraint *motor : {muscle, zone}) {
                motor->setLimits(0.0f, 500.0f);
                motor->setResponse(0.0f, 0.0f);
            }
            MuscleRig rig = arm();
            rig.compensate = true;
            rig.substep = simulation.settings().fixedTimeStep / static_cast<double>(simulation.settings().substeps);
            rig.joints[0].anchor = {0.25f, 0.0f, 0.0f};
            PhysicalInstance *parts[]{post, hand};
            const std::pair<MotorConstraint *, MotorConstraint *> motors[]{{muscle, zone}};
            const MusclesHandle handle = simulation.addMuscles(rig, parts, motors);
            simulation.setMusclesEnabled(handle, enabled);
            hands.push_back(hand);
        }
        // Limp, it swings like a pendulum: the lowest it gets is what tells.
        float lowest = 10.0f;
        for (int tick = 0; tick < 480; ++tick) {
            simulation.step();
            lowest = std::min(lowest, hands[0]->worldPFrame().position.y);
            if (std::getenv("MUSCLES_TRACE") && tick % 60 == 59)
                std::cerr << (enabled ? "on " : "off ") << tick + 1 << " y=" << hands[0]->worldPFrame().position.y << '\n';
        }
        for (const PhysicalInstance *hand : hands)
            check(near(hand->worldPFrame().position.y, hands[0]->worldPFrame().position.y, 1e-4), "four arms alike");
        return lowest;
    }

    void driven() {
        const float one = held(1, true), six = held(6, true);
        check(near(one, 2.0, 0.01), "the arm is held level, not at " + std::to_string(one));
        check(one == six, "the same on six workers");
        check(held(1, false) < 1.8f, "and falls when the muscles are off");
    }

    // An arm on a post in the World, driven by muscles.
    struct Arm {
        york::engine::Part *post{}, *hand{};
        york::engine::MotorConstraint *muscle{}, *zone{};
        MusclesHandle handle;
    };
    Arm build(york::engine::World &world, Simulation &simulation) {
        using namespace york::engine;
        const auto part = [&](const glm::vec3 at, const BodyMode mode) {
            auto made = std::make_unique<Part>();
            Part *raw = made.get();
            raw->setSize({0.4f, 0.1f, 0.1f});
            raw->setLocalPFrame(PFrame{at});
            raw->setBodyMode(mode);
            world.addChild(std::move(made));
            return raw;
        };
        Arm arm_;
        arm_.post = part({0.0f, 2.0f, 0.0f}, BodyMode::Static);
        arm_.hand = part({0.5f, 2.0f, 0.0f}, BodyMode::Dynamic);
        arm_.hand->setMass(2.0f);
        const auto attach = [](Part *to, const glm::vec3 at) {
            auto made = std::make_unique<Attachment>();
            Attachment *raw = made.get();
            raw->setLocalPFrame(PFrame{at});
            to->addChild(std::move(made));
            return raw;
        };
        Attachment *a = attach(arm_.post, {0.25f, 0.0f, 0.0f}), *b = attach(arm_.hand, {-0.25f, 0.0f, 0.0f});
        const auto join = [&](auto made) {
            auto *raw = made.get();
            raw->setAttachments(a, b);
            world.addChild(std::move(made));
            return raw;
        };
        join(std::make_unique<BallSocketConstraint>());
        arm_.muscle = join(std::make_unique<MotorConstraint>());
        MotorConstraint *zone = arm_.zone = join(std::make_unique<MotorConstraint>());
        for (MotorConstraint *motor : {arm_.muscle, zone}) {
            motor->setLimits(0.0f, 500.0f);
            motor->setResponse(0.0f, 0.0f);
        }
        MuscleRig rig = arm();
        rig.substep = simulation.settings().fixedTimeStep / static_cast<double>(simulation.settings().substeps);
        rig.joints[0].anchor = {0.25f, 0.0f, 0.0f};
        PhysicalInstance *parts[]{arm_.post, arm_.hand};
        const std::pair<MotorConstraint *, MotorConstraint *> motors[]{{arm_.muscle, zone}};
        arm_.handle = simulation.addMuscles(rig, parts, motors);
        return arm_;
    }

    // A bone's spin is drawn by the simulation each tick: a limp arm spun about its
    // own axis is stopped by it, and spins on without.
    void spun() {
        for (const bool holding : {false, true}) {
            york::engine::World world;
            Simulation simulation{world, {.gravity = {0.0f, 0.0f, 0.0f}, .workerCount = 1}};
            const Arm figure = build(world, simulation);
            MuscleRig &rig = *simulation.muscles(figure.handle);
            rig.joints[0].active = false;
            rig.bones[1].spinRate = 250.0;
            rig.bones[1].spinHold = holding ? 1.0 : 0.0;
            const BodyHandle hand = simulation.bodyFor(*figure.hand).value();
            simulation.setAngularVelocity(hand, {3.0f, 0.0f, 0.0f});
            for (int tick = 0; tick < 24; ++tick) simulation.step();
            const float spin = glm::length(simulation.body(hand)->angularVelocity);
            check(holding ? spin < 0.01f : spin > 1.0f, "spin after 0.1 s: " + std::to_string(spin));
        }
    }

    // Muscles taken away from inside a tick, by any of the callbacks a script
    // runs in, are gone at once; another figure goes on being driven.
    void removedMidTick() {
        using namespace york::engine;
        for (const std::string when : {"before", "after", "contact"}) {
            World world;
            Simulation simulation{world, {.workerCount = 6}};
            const Arm going = build(world, simulation), staying = build(world, simulation);
            going.hand->setCollisionMask(0);
            // Something to land on something while the arms are held.
            for (const float height : {0.0f, 1.0f}) {
                auto made = std::make_unique<Part>();
                made->setSize({1.0f, 0.2f, 1.0f});
                made->setLocalPFrame(PFrame{glm::vec3{8.0f, height, 0.0f}});
                made->setBodyMode(height > 0.0f ? BodyMode::Dynamic : BodyMode::Static);
                world.addChild(std::move(made));
            }
            bool armed = false, removed = false;
            const auto take = [&] {
                if (!armed || removed) return;
                removed = true;
                simulation.removeMuscles(going.handle);
                check(!simulation.muscles(going.handle), "gone at once, " + when);
                simulation.removeMuscles(going.handle); // twice does nothing
                simulation.setMusclesEnabled(going.handle, true);
            };
            const auto onBefore = simulation.PreSimulation.connect([&](float) { if (when == "before") take(); });
            const auto onAfter = simulation.PostSimulation.connect([&](float) { if (when == "after") take(); });
            const auto onContact = simulation.ContactBegin.connect([&](const ContactEvent &) { if (when == "contact") take(); });
            for (int tick = 0; tick < 480; ++tick) {
                armed = tick >= 10;
                simulation.step();
            }
            check(removed, "the callback ran, " + when);
            check(simulation.muscles(staying.handle) != nullptr, "the other is still there, " + when);
            check(near(staying.hand->worldPFrame().position.y, 2.0, 0.05), "the other is still held, " + when);
        }
    }

    // Parts, a motor or everything destroyed before the muscles are removed:
    // the joints that lost something are passed over.
    void partsGoneFirst() {
        using namespace york::engine;
        for (const std::string what : {"hand", "post", "motor", "zone", "everything"}) {
            World world;
            Simulation simulation{world, {.workerCount = 6}};
            const Arm broken = build(world, simulation), whole = build(world, simulation);
            broken.hand->setCollisionMask(0);
            for (int tick = 0; tick < 10; ++tick) simulation.step();
            if (what == "hand") broken.hand->destroy();
            if (what == "post") broken.post->destroy();
            if (what == "motor") broken.muscle->destroy();
            if (what == "zone") broken.zone->destroy();
            if (what == "everything") world.destroy();
            for (int tick = 0; tick < 240; ++tick) simulation.step();
            const MuscleRig *rig = simulation.muscles(broken.handle);
            check(rig && rig->joints[0].active, "what was asked of the joint is kept, " + what);
            if (what == "hand") check(rig->joints[0].carried.empty(), "a bone that is gone weighs nothing");
            if (what == "zone") check(broken.hand->worldPFrame().position.y < 1.9f, "without its zone the joint is limp");
            if (what != "everything")
                check(near(whole.hand->worldPFrame().position.y, 2.0, 0.05), "the whole one is held, " + what);
            simulation.removeMuscles(broken.handle);
            simulation.removeMuscles(whole.handle);
            check(!simulation.muscles(broken.handle), "removed after the parts, " + what);
            simulation.step();
        }
    }

    // Held, then let go of, then held again.
    void disabledAfterDriving() {
        york::engine::World world;
        Simulation simulation{world, {.workerCount = 1}};
        const Arm figure = build(world, simulation);
        figure.hand->setCollisionMask(0);
        const auto lowest = [&] {
            float least = 10.0f;
            for (int tick = 0; tick < 240; ++tick) {
                simulation.step();
                least = std::min(least, figure.hand->worldPFrame().position.y);
            }
            return least;
        };
        check(near(lowest(), 2.0, 0.05), "held");
        simulation.setMusclesEnabled(figure.handle, false);
        check(lowest() < 1.8f, "limp once disabled");
        simulation.setMusclesEnabled(figure.handle, true);
        lowest();
        check(near(lowest(), 2.0, 0.05), "held again");

        MuscleRig wrong = arm();
        wrong.joints[0].limit.strength = -50.0;
        york::engine::PhysicalInstance *parts[]{figure.post, figure.hand};
        const std::pair<york::engine::MotorConstraint *, york::engine::MotorConstraint *> motors[]{{figure.muscle, figure.zone}};
        bool refused = false;
        try { (void)simulation.addMuscles(wrong, parts, motors); } catch (const std::invalid_argument &) { refused = true; }
        check(refused, "a limit that pushes the wrong way is refused");
    }

    // A figure of 18 joints in a random pose.
    MuscleRig figure(const unsigned seed) {
        std::mt19937 random{seed};
        std::uniform_real_distribution<float> spread{-0.6f, 0.6f};
        const auto turn = [&] { return glm::normalize(glm::quat{1.0f, spread(random), spread(random), spread(random)}); };
        MuscleRig rig;
        for (int bone = 0; bone < 19; ++bone)
            rig.bones.push_back({.mass = 3.0, .inertia = {0.03f, 0.005f, 0.03f}, .rotation = turn(),
                                 .position = {spread(random), spread(random), spread(random)}});
        for (std::uint32_t child = 1; child < 19; ++child) {
            MuscleJoint joint;
            joint.parent = child < 6 ? child - 1 : child - 4;
            joint.child = child;
            joint.parentFrame = turn();
            joint.childFrame = turn();
            joint.target = turn();
            joint.stiffness = 900.0;
            joint.damping = 40.0;
            joint.limit = {.lower = -0.5, .upper = 1.5, .lowerZone = 0.3, .upperZone = 0.3, .swing = 0.7, .swingZone = 0.3,
                           .strength = 90.0, .damping = 4.0};
            for (std::uint32_t bone = child; bone < 19; bone += 4) joint.carried.push_back(bone);
            rig.joints.push_back(joint);
        }
        return rig;
    }

    bool same(const MuscleRig &a, const MuscleRig &b) {
        for (std::size_t i = 0; i < a.joints.size(); ++i)
            if (std::memcmp(&a.joints[i].muscle, &b.joints[i].muscle, sizeof a.joints[i].muscle) != 0 ||
                std::memcmp(&a.joints[i].zone, &b.joints[i].zone, sizeof a.joints[i].zone) != 0) return false;
        return true;
    }

    void sideBySide(const bool bench) {
        constexpr glm::vec3 gravity{0.0f, -9.81f, 0.0f};
        std::vector<MuscleRig> alone, together;
        for (unsigned seed = 0; seed < 20; ++seed) alone.push_back(figure(seed));
        together = alone;
        const int rounds = bench ? 2000 : 20;
        const auto started = std::chrono::steady_clock::now();
        for (int round = 0; round < rounds; ++round)
            for (auto &rig : alone) solveMuscles(rig, gravity);
        const auto serial = std::chrono::steady_clock::now();
        detail::Workers workers{6};
        for (int round = 0; round < rounds; ++round)
            workers.parallelFor(together.size(), [&](const std::size_t begin, const std::size_t end) {
                for (std::size_t index = begin; index < end; ++index) solveMuscles(together[index], gravity);
            });
        const auto finished = std::chrono::steady_clock::now();
        for (std::size_t index = 0; index < alone.size(); ++index)
            check(same(alone[index], together[index]), "a rig came out different on a worker");
        if (bench) {
            const auto us = [&](auto from, auto to) { return std::chrono::duration<double, std::micro>(to - from).count() / rounds; };
            std::cout << "20 figures, 18 joints each: " << us(started, serial) << " us on one thread, "
                      << us(serial, finished) << " us on six\n";
        }
    }
}

int main(const int argc, char **argv) {
    try {
        cases();
        driven();
        spun();
        removedMidTick();
        partsGoneFirst();
        disabledAfterDriving();
        sideBySide(argc > 1 && std::string{argv[1]} == "--bench");
        std::cout << "MusclesTest passed\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "MusclesTest: " << error.what() << '\n';
        return 1;
    }
}
