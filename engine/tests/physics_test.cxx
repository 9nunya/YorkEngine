#include <chrono>
#include <cmath>
#include <thread>
#include "engine/physics/detail/workers.hxx"
#include <iostream>
#include <memory>
#include <random>
#include <stdexcept>
#include <vector>

#include "engine/core/world/world.hxx"
#include "engine/physics/detail/collision.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/render/part_instance.hxx"
#include "engine/render/visual_scene.hxx"

namespace {
    using namespace york::engine;
    using namespace york::engine::physics;

    void check(bool condition, const char *message) {
        if (!condition)
            throw std::runtime_error(message);
    }

    bool near(float actual, float expected, float tolerance = 1e-4f) {
        return std::abs(actual - expected) < tolerance;
    }

    RigidBody makeBody(CollisionGeometry shape, BodyMode mode, glm::vec3 position) {
        BodyDescription description;
        description.mode = mode;
        description.colliders.push_back(Collider{.geometry = std::move(shape)});
        return makeRigidBody(description, PFrame{.position = position});
    }

    void testStaticBroadphase() {
        detail::StaticBroadphase tree;
        std::vector<RigidBody> storage;
        for (int i = 0; i < 240; ++i)
            storage.push_back(makeBody(Shapes::Box{1.5f, 0.5f, 1.5f},
                i < 200 ? BodyMode::Static : i < 230 ? BodyMode::Dynamic : BodyMode::Kinematic,
                {static_cast<float>(i % 20), 0.0f, static_cast<float>((i / 20) % 10)}));
        std::vector<RigidBody *> bodies;
        std::vector<detail::Aabb> boxes(storage.size());
        std::vector<std::span<const detail::Aabb>> colliderBounds;
        for (std::size_t i = 0; i < storage.size(); ++i) {
            bodies.push_back(&storage[i]);
            colliderBounds.emplace_back(&boxes[i], 1);
        }
        const auto update = [&] {
            for (std::size_t i = 0; i < storage.size(); ++i)
                boxes[i] = detail::bounds(storage[i].colliders[0], storage[i].worldPose);
        };
        for (int scene = 0; scene < 6; ++scene) {
            if (scene == 2) storage[22].worldPose.position += glm::vec3{7, 0, 4};
            if (scene == 3) storage[22].mode = BodyMode::Kinematic;
            if (scene == 4) storage[239].mode = BodyMode::Static;
            if (scene == 5) std::swap(storage[7], storage[238]);
            update();
            tree.refresh(bodies, colliderBounds);
            check(tree.active(), "static BVH fixture must reach its real query path");
            for (int substep = 0; substep < 4; ++substep) {
                storage[213].worldPose.position.x += 0.65f;
                update();
                const auto expected = detail::candidatePairs(bodies, false, false, colliderBounds);
                check(!expected.empty() && tree.pairs(colliderBounds) == expected,
                      "static BVH must match every overlapping pair in existing order");
            }
        }
    }

    void testWorkerCompletion() {
        detail::Workers workers{4};
        std::vector<unsigned> visited(51);
        for (unsigned pass = 1; pass <= 32; ++pass) {
            workers.parallelFor(visited.size(), [&](std::size_t begin, std::size_t end) {
                if (begin == 3) std::this_thread::sleep_for(std::chrono::milliseconds{1});
                for (auto i = begin; i < end; ++i) ++visited[i];
            });
            for (auto n : visited) check(n == pass, "worker completion lost or repeated a chunk");
        }
    }

    void testCollisionPairs() {
        const std::vector<CollisionGeometry> shapes{
            Shapes::Sphere{0.5f}, Shapes::Box{1.0f, 1.0f, 1.0f}, Shapes::Capsule{0.5f, 1.0f},
        };
        for (const auto &shapeA : shapes) {
            for (const auto &shapeB : shapes) {
                auto a = makeBody(shapeA, BodyMode::Dynamic, {0.0f, 0.0f, 0.0f});
                auto b = makeBody(shapeB, BodyMode::Static, {0.7f, 0.0f, 0.0f});
                std::vector<detail::Contact> contacts;
                detail::contacts(a, b, contacts);
                check(!contacts.empty(), "expected primitive contact");
                check(contacts.front().normal.x > 0.5f, "contact normal must point from A to B");
                b.worldPose.position.x = 5.0f;
                contacts.clear();
                detail::contacts(a, b, contacts);
                check(contacts.empty(), "separated primitives must not contact");
            }
        }
    }

    // Self-collision bits describe one figure's own bones: they decide within
    // its group only. Two figures always collide (torso through torso let
    // one figure's arms get trapped inside the other).
    void testSelfCollisionFilter() {
        auto make = [](std::uint32_t group, std::uint32_t category, std::uint32_t mask, bool self, float x) {
            BodyDescription description;
            description.mode = BodyMode::Dynamic;
            Collider collider{.geometry = Shapes::Sphere{0.5f}};
            collider.filter = CollisionFilter{.category = category, .mask = mask, .group = group, .selfCollide = self};
            description.colliders.push_back(collider);
            return makeRigidBody(description, PFrame{.position = {x, 0.0f, 0.0f}});
        };
        auto touching = [](RigidBody a, RigidBody b) {
            std::vector<detail::Contact> contacts;
            detail::contacts(a, b, contacts);
            return !contacts.empty();
        };
        // Bit 2 and bit 3, each masking the other out (chest and spine).
        const std::uint32_t chest = 1u << 2, spine = 1u << 3;
        check(!touching(make(7, chest, 1u | chest, true, 0.0f), make(7, spine, 1u | spine, true, 0.7f)),
              "same figure: masked-out bones must not collide");
        check(touching(make(7, chest, 1u | spine, true, 0.0f), make(7, spine, 1u | chest, true, 0.7f)),
              "same figure: masked-in bones must collide");
        check(!touching(make(7, chest, ~0u, false, 0.0f), make(7, spine, ~0u, false, 0.7f)),
              "same group without self-collision must not collide");
        check(touching(make(7, chest, 1u | chest, true, 0.0f), make(8, chest, 1u | chest, true, 0.7f)),
              "two self-colliding figures must collide whatever their bone masks");
        check(!touching(make(0, 2u, 2u, false, 0.0f), make(0, 4u, 4u, false, 0.7f)),
              "plain category/mask still filters");
    }

    void testReparentingAndNestedBodies() {
        World world;
        VisualScene visual{world};
        Simulation simulation{world, {.gravity = {0.0f, 0.0f, 0.0f}}};

        auto parent = std::make_unique<Part>();
        auto *parentPart = parent.get();
        parentPart->setBodyMode(BodyMode::Dynamic);
        parentPart->setPosition({10.0f, 0.0f, 0.0f});
        auto child = std::make_unique<Part>();
        auto *childPart = child.get();
        childPart->setBodyMode(BodyMode::Dynamic);
        childPart->setPosition({0.0f, 3.0f, 0.0f});

        // Register the child first to exercise writeback independent of handle order.
        world.addChild(std::move(child));
        world.addChild(std::move(parent));
        const BodyHandle childHandle = simulation.bodyFor(*childPart).value();
        const BodyHandle parentHandle = simulation.bodyFor(*parentPart).value();
        simulation.setLinearVelocity(childHandle, {0.0f, 2.0f, 0.0f});
        simulation.setLinearVelocity(parentHandle, {3.0f, 0.0f, 0.0f});
        parentPart->reparentChild(*childPart);
        check(simulation.bodyFor(*childPart) == childHandle, "reparenting changed body handle");
        check(near(simulation.body(childHandle)->linearVelocity.y, 2.0f), "reparenting lost velocity");
        check(near(simulation.body(childHandle)->worldPose.position.x, 10.0f), "reparent pose not updated");

        simulation.step();
        const auto *childBody = simulation.body(childHandle);
        check(near(childBody->worldPose.position.x, 10.0f), "parent motion moved dynamic child body");
        check(near(childPart->worldPosition().x, childBody->worldPose.position.x), "nested child pose diverged");
        check(near(childPart->worldPosition().y, childBody->worldPose.position.y), "nested child height diverged");
        bool foundChild = false;
        for (const auto &item : visual.renderItems()) {
            if (near(item.worldTransform[3].x, childPart->worldPosition().x) &&
                near(item.worldTransform[3].y, childPart->worldPosition().y))
                foundChild = true;
        }
        check(foundChild, "nested child visual pose did not synchronize");

        auto detached = parentPart->removeChild(*childPart);
        check(simulation.body(childHandle) == nullptr, "detached body was not removed");
        world.addChild(std::move(detached));
        check(simulation.bodyFor(*childPart).value() != childHandle, "stale handle reused after detachment");
    }

    // 120 frames a second get two and three 300 Hz ticks by turns; what is
    // drawn still has to move as far every frame, and the physics not notice.
    void testDrawnBetweenTicks() {
        const auto run = [](const bool blended, float &worst, float &last) {
            World world;
            Simulation simulation{world, {.gravity = {0.0f, 0.0f, 0.0f}, .fixedTimeStep = 1.0f / 300.0f}};
            auto owned = std::make_unique<Part>();
            Part *part = owned.get();
            part->setBodyMode(BodyMode::Dynamic);
            world.addChild(std::move(owned));
            simulation.setLinearVelocity(simulation.bodyFor(*part).value(), {3.0f, 0.0f, 0.0f});
            worst = 0.0f;
            float before = 0.0f;
            for (int frame = 0; frame < 60; ++frame) {
                simulation.showTicked();
                simulation.advance(1.0f / 120.0f);
                if (blended)
                    simulation.showBetweenTicks();
                const float x = part->worldPFrame().position.x;
                if (frame > 4)
                    worst = std::max(worst, std::abs(x - before - 3.0f / 120.0f));
                before = x;
            }
            simulation.showTicked();
            last = part->worldPFrame().position.x;
            // Put somewhere by hand after the tick: it is drawn there.
            part->setPosition({50.0f, 0.0f, 0.0f});
            simulation.showBetweenTicks();
            check(near(part->worldPFrame().position.x, 50.0f), "a body moved by hand was drawn elsewhere");
            simulation.showTicked();
            check(near(part->worldPFrame().position.x, 50.0f), "a body moved by hand was put back");
        };
        float uneven = 0.0f, even = 0.0f, plain = 0.0f, blended = 0.0f;
        run(false, uneven, plain);
        run(true, even, blended);
        check(uneven > 0.004f, "ticks and frames were expected not to line up");
        check(even < 0.0005f, "bodies drawn between ticks move unevenly");
        check(plain == blended, "drawing between ticks changed the simulation");
    }

    void testContactEvents() {
        World world;
        Simulation simulation{world, {.gravity = {0.0f, 0.0f, 0.0f}}};
        auto sensor = std::make_unique<Part>();
        Collider trigger;
        trigger.filter.sensor = true;
        sensor->setColliders({trigger});
        world.addChild(std::move(sensor));
        auto ball = std::make_unique<Part>(Part::Shape::Ball);
        auto *ballPart = ball.get();
        ball->setBodyMode(BodyMode::Dynamic);
        ball->setPosition({0.5f, 0.0f, 0.0f});
        world.addChild(std::move(ball));
        int begins = 0, persists = 0, ends = 0;
        bool reportedSensor = false;
        auto beginConnection = simulation.ContactBegin.connect([&](ContactEvent event) {
            reportedSensor = event.sensor;
            ++begins;
        });
        auto persistConnection = simulation.ContactPersist.connect([&](ContactEvent) { ++persists; });
        auto endConnection = simulation.ContactEnd.connect([&](ContactEvent) { ++ends; });
        simulation.step();
        simulation.step();
        check(begins == 1 && persists == 1 && reportedSensor, "contact begin/persist events incorrect");
        check(near(ballPart->worldPosition().x, 0.5f), "sensor applied an impulse");
        ballPart->setPosition({4.0f, 0.0f, 0.0f});
        simulation.step();
        check(ends == 1, "contact end event missing");
        beginConnection.disconnect();
        persistConnection.disconnect();
        endConnection.disconnect();

        int destroyedBegins = 0;
        auto destroyConnection = simulation.ContactBegin.connect([&](ContactEvent) {
            ++destroyedBegins;
            ballPart->destroy();
        });
        ballPart->setPosition({0.5f, 0.0f, 0.0f});
        simulation.step();
        check(destroyedBegins == 1 && simulation.bodyCount() == 1,
              "destroying a body during contact notification failed");
        simulation.step();
        destroyConnection.disconnect();
    }

    void testConvexContacts() {
        Shapes::ConvexHull hull{{{-0.5f, -0.5f, -0.5f}, {-0.5f, -0.5f, 0.5f},
                                 {-0.5f, 0.5f, -0.5f}, {-0.5f, 0.5f, 0.5f},
                                 {0.5f, -0.5f, -0.5f}, {0.5f, -0.5f, 0.5f},
                                 {0.5f, 0.5f, -0.5f}, {0.5f, 0.5f, 0.5f}}};
        for (const CollisionGeometry &other : std::vector<CollisionGeometry>{
                 Shapes::Box{}, Shapes::Sphere{0.5f}, Shapes::Capsule{0.5f, 1.0f}, hull}) {
            auto a = makeBody(hull, BodyMode::Dynamic, {0.0f, 0.0f, 0.0f});
            auto b = makeBody(other, BodyMode::Static, {0.7f, 0.0f, 0.0f});
            std::vector<detail::Contact> contacts;
            detail::contacts(a, b, contacts);
            check(!contacts.empty(), "overlapping convex pair missing contact");
            check(contacts.front().normal.x > 0.5f && contacts.front().penetration > 0.1f,
                  "convex contact normal or penetration incorrect");
            std::vector<detail::Contact> reversed;
            detail::contacts(b, a, reversed);
            if (reversed.empty() || reversed.front().normal.x >= -0.5f)
                throw std::runtime_error("reversed convex contact failed for geometry " +
                                         std::to_string(other.index()));
            b.worldPose.position.x = 5.0f;
            contacts.clear();
            detail::contacts(a, b, contacts);
            check(contacts.empty(), "separated convex pair generated contact");
        }
    }

    void testConvexAgainstBoxReference() {
        const Shapes::ConvexHull cube{{{-0.5f, -0.5f, -0.5f}, {-0.5f, -0.5f, 0.5f},
                                       {-0.5f, 0.5f, -0.5f}, {-0.5f, 0.5f, 0.5f},
                                       {0.5f, -0.5f, -0.5f}, {0.5f, -0.5f, 0.5f},
                                       {0.5f, 0.5f, -0.5f}, {0.5f, 0.5f, 0.5f}}};
        std::mt19937 random{431};
        std::uniform_real_distribution<float> position{-1.5f, 1.5f};
        std::uniform_real_distribution<float> angle{-3.0f, 3.0f};
        for (int index = 0; index < 1000; ++index) {
            auto hull = makeBody(cube, BodyMode::Dynamic, {});
            auto reference = makeBody(Shapes::Box{}, BodyMode::Dynamic, {});
            auto other = makeBody(Shapes::Box{}, BodyMode::Static,
                                  {position(random), position(random), position(random)});
            hull.worldPose.rotation = glm::quat{glm::vec3{angle(random), angle(random), angle(random)}};
            reference.worldPose.rotation = hull.worldPose.rotation;
            other.worldPose.rotation = glm::quat{glm::vec3{angle(random), angle(random), angle(random)}};
            std::vector<detail::Contact> hullContacts, boxContacts;
            detail::contacts(hull, other, hullContacts);
            detail::contacts(reference, other, boxContacts);
            check(hullContacts.empty() == boxContacts.empty(), "convex collision disagrees with box reference");
            if (!hullContacts.empty())
                check(glm::dot(hullContacts.front().normal, boxContacts.front().normal) > 0.95f,
                      "convex contact normal disagrees with box reference");
        }
    }

    void testContactImpulseAndFriction() {
        const auto run = [](float friction, float horizontalVelocity, float verticalVelocity) {
            World world;
            Simulation simulation{world, {.gravity = {0.0f, 0.0f, 0.0f}, .fixedTimeStep = 1.0f / 60.0f,
                                          .substeps = 1, .solverIterations = 8}};
            auto floor = std::make_unique<Part>(Part::Shape::Box, glm::vec3{10.0f, 1.0f, 10.0f});
            Collider surface;
            surface.geometry = Shapes::Box{10.0f, 10.0f, 1.0f};
            surface.material.friction = friction;
            floor->setColliders({surface});
            floor->setPosition({0.0f, -0.5f, 0.0f});
            world.addChild(std::move(floor));
            auto ball = std::make_unique<Part>(Part::Shape::Ball);
            Collider sphere;
            sphere.geometry = Shapes::Sphere{0.5f};
            sphere.material.friction = friction;
            ball->setColliders({sphere});
            ball->setBodyMode(BodyMode::Dynamic);
            ball->setPosition({0.0f, 0.49f, 0.0f});
            auto *part = ball.get();
            world.addChild(std::move(ball));
            const BodyHandle handle = simulation.bodyFor(*part).value();
            simulation.setLinearVelocity(handle, {horizontalVelocity, verticalVelocity, 0.0f});
            simulation.step();
            return simulation.body(handle)->linearVelocity;
        };
        const glm::vec3 sliding = run(0.0f, 2.0f, -1.0f);
        const glm::vec3 friction = run(1.0f, 2.0f, -1.0f);
        check(near(sliding.x, 2.0f, 1e-3f) && std::abs(sliding.y) < 1e-3f,
              "frictionless contact altered tangent or failed to stop impact");
        check(friction.x < sliding.x - 0.1f && std::abs(friction.y) < 1e-3f,
              "contact friction did not reduce sliding");
    }

    void testCapsuleBoxClosestPoint() {
        // Compare against the original convex-distance search for rotated and
        // axis-aligned capsules, including face, edge, and corner contacts.
        std::mt19937 random{9127};
        std::uniform_real_distribution<float> position{-1.7f, 1.7f};
        std::uniform_real_distribution<float> angle{-3.0f, 3.0f};
        Collider box{.geometry = Shapes::Box{2.0f, 1.2f, 1.5f}};
        Collider capsule{.geometry = Shapes::Capsule{0.4f, 1.3f}};
        Collider sphere{.geometry = Shapes::Sphere{0.4f}};
        const PFrame boxPose{};
        for (int i = 0; i < 1000; ++i) {
            PFrame pose{.position = {position(random), position(random), position(random)},
                        .rotation = glm::quat{glm::vec3{angle(random), angle(random), angle(random)}}};
            if (i % 3 == 0) pose.rotation = glm::quat{1, 0, 0, 0};
            const glm::vec3 axis = pose.rotation * glm::vec3{0, 0.65f, 0};
            const glm::vec3 start = pose.position - axis, end = pose.position + axis;
            const auto distance = [&](float t) {
                const glm::vec3 point = glm::mix(start, end, t);
                const glm::vec3 offset = point - glm::clamp(point, glm::vec3{-1.0f, -0.75f, -0.6f},
                                                            glm::vec3{1.0f, 0.75f, 0.6f});
                return glm::dot(offset, offset);
            };
            float lower = 0.0f, upper = 1.0f;
            for (int step = 0; step < 32; ++step) {
                const float left = (2 * lower + upper) / 3, right = (lower + 2 * upper) / 3;
                if (distance(left) < distance(right)) upper = right;
                else lower = left;
            }
            detail::ShapeContact actual, expected;
            const bool hit = detail::intersect(capsule, pose, box, boxPose, actual);
            const bool reference = detail::intersect(sphere, PFrame{.position = glm::mix(start, end, (lower + upper) * 0.5f)},
                                                     box, boxPose, expected);
            check(hit == reference, "capsule-box closest point changed collision result");
            if (hit && distance((lower + upper) * 0.5f) > 1e-8f) {
                check(std::abs(actual.penetration - expected.penetration) < 2e-4f &&
                      glm::dot(actual.normal, expected.normal) > 0.999f,
                      "capsule-box closest point changed contact");
            }
        }
    }

    void testBroadphaseSimdParity() {
        std::mt19937 random{832};
        std::uniform_real_distribution<float> position{-3.0f, 3.0f};
        std::vector<RigidBody> storage;
        storage.reserve(128);
        for (int index = 0; index < 128; ++index)
            storage.push_back(makeBody(Shapes::Box{}, BodyMode::Dynamic,
                                       {position(random), position(random), position(random)}));
        std::vector<RigidBody *> bodies;
        for (auto &body : storage) bodies.push_back(&body);
        check(detail::candidatePairs(bodies, false) == detail::candidatePairs(bodies, true),
              "SIMD broadphase differs from scalar reference");
    }

    void testParallelParity() {
        const auto run = [](unsigned workers) {
            World world;
            Simulation simulation{world, {.workerCount = workers}};
            auto floor = std::make_unique<Part>(Part::Shape::Box, glm::vec3{40.0f, 1.0f, 40.0f});
            floor->setPosition({0.0f, -0.5f, 0.0f});
            world.addChild(std::move(floor));
            std::vector<Part *> parts;
            for (int index = 0; index < 48; ++index) {
                auto box = std::make_unique<Part>();
                parts.push_back(box.get());
                box->setBodyMode(BodyMode::Dynamic);
                box->setPosition({static_cast<float>(index % 8) * 1.1f, 0.49f,
                                  static_cast<float>(index / 8) * 1.1f});
                world.addChild(std::move(box));
            }
            for (int tick = 0; tick < 30; ++tick) simulation.step();
            std::vector<glm::vec3> positions;
            for (const Part *part : parts) positions.push_back(part->worldPosition());
            return positions;
        };
        const auto scalar = run(1);
        const auto parallel = run(4);
        for (std::size_t index = 0; index < scalar.size(); ++index)
            check(glm::length(scalar[index] - parallel[index]) < 1e-5f,
                  "parallel narrowphase differs from scalar reference");
    }

    void testBoxStack() {
        World world;
        Simulation simulation{world};
        auto floor = std::make_unique<Part>(Part::Shape::Box, glm::vec3{10.0f, 1.0f, 10.0f});
        floor->setPosition({0.0f, -0.5f, 0.0f});
        world.addChild(std::move(floor));
        std::vector<Part *> boxes;
        for (int index = 0; index < 3; ++index) {
            auto box = std::make_unique<Part>();
            boxes.push_back(box.get());
            box->setBodyMode(BodyMode::Dynamic);
            box->setPosition({0.0f, 0.51f + static_cast<float>(index), 0.0f});
            world.addChild(std::move(box));
        }
        for (int step = 0; step < 600; ++step)
            simulation.step();
        check(simulation.diagnostics().bodies == 4, "diagnostic body count incorrect");
        check(simulation.diagnostics().candidatePairs > 0 && simulation.diagnostics().contactPoints > 0,
              "diagnostic contact counters missing");
        check(simulation.diagnostics().maxPenetration < 0.15f, "stack penetration excessive");
        check(simulation.diagnostics().simulationMilliseconds > 0.0, "simulation timing missing");
        for (std::size_t index = 0; index < boxes.size(); ++index) {
            const glm::vec3 position = boxes[index]->worldPosition();
            check(near(position.y, 0.5f + static_cast<float>(index), 0.15f), "box stack did not settle");
            check(std::abs(position.x) < 0.15f && std::abs(position.z) < 0.15f, "box stack drifted");
        }
    }

    // The solver finds a body's mass by its index, which is handed out only when the static data is
    // made again: a changed property must not lose it.
    void testPropertyChangeKeepsSolverIndex() {
        World world;
        Simulation simulation{world};
        auto floor = std::make_unique<Part>(Part::Shape::Box, glm::vec3{10.0f, 1.0f, 10.0f});
        floor->setPosition({0.0f, -0.5f, 0.0f});
        world.addChild(std::move(floor));
        std::vector<Part *> boxes;
        for (int index = 0; index < 3; ++index) {
            auto box = std::make_unique<Part>();
            boxes.push_back(box.get());
            box->setBodyMode(BodyMode::Dynamic);
            box->setPosition({0.0f, 0.51f + static_cast<float>(index), 0.0f});
            world.addChild(std::move(box));
        }
        for (int step = 0; step < 60; ++step)
            simulation.step();
        for (Part *box : boxes) {
            const BodyHandle handle = simulation.bodyFor(*box).value();
            const auto before = simulation.body(handle)->solverIndex;
            check(before != 0, "a box shares the floor's place in the solver");
            box->setFriction(0.6f);
            simulation.step();
            check(simulation.body(handle)->solverIndex == before, "a changed property lost the body's place in the solver");
        }
    }

    void testShowcaseRestingStacks(float timeStep, unsigned substeps) {
        World world;
        Simulation simulation{world, {.fixedTimeStep = timeStep, .substeps = substeps,
                                      .solverIterations = 8, .maxStepsPerFrame = 8}};
        auto floor = std::make_unique<Part>(Part::Shape::Box, glm::vec3{30.0f, 1.0f, 30.0f});
        floor->setPosition({0.0f, -0.5f, 0.0f});
        Part *floorPart = floor.get();
        world.addChild(std::move(floor));
        int persisted = 0;
        auto connection = simulation.ContactPersist.connect([&](ContactEvent) { ++persisted; });
        std::vector<BodyHandle> bricks;
        std::vector<glm::vec3> initialPositions;
        for (int stack = 0; stack < 3; ++stack) {
            for (int level = 0; level < 4; ++level) {
                for (int column = 0; column < 2; ++column) {
                    auto brick = std::make_unique<Part>(Part::Shape::Box, glm::vec3{1.0f, 0.5f, 0.65f});
                    brick->setBodyMode(BodyMode::Dynamic);
                    const glm::vec3 position{(stack - 1) * 3.2f + (column - 0.5f) * 1.03f,
                                             0.255f + level * 0.51f, -4.0f};
                    brick->setPosition(position);
                    auto *part = brick.get();
                    world.addChild(std::move(brick));
                    bricks.push_back(simulation.bodyFor(*part).value());
                    initialPositions.push_back(position);
                }
            }
        }
        for (int tick = 0; tick < static_cast<int>(10.0f / timeStep); ++tick)
            simulation.step();
        float maxDrift = 0.0f;
        float maxSpeed = 0.0f;
        for (std::size_t i = 0; i < bricks.size(); ++i) {
            const RigidBody &body = *simulation.body(bricks[i]);
            maxDrift = std::max(maxDrift, glm::length(body.worldPose.position - initialPositions[i]));
            maxSpeed = std::max(maxSpeed, glm::length(body.linearVelocity));
        }
        std::cout << "showcase dt=" << timeStep << " drift=" << maxDrift << " speed=" << maxSpeed
                  << " contacts=" << simulation.diagnostics().contactPoints << '\n';
        check(maxDrift < 0.15f && maxSpeed < 0.05f, "showcase stacks drifted or jittered");
        for (const BodyHandle brick : bricks)
            check(simulation.body(brick)->sleeping, "resting showcase brick did not sleep");
        check(persisted > 0, "sleeping contacts stopped emitting events");
        const BodyHandle top = bricks[6];
        const glm::vec3 before = simulation.body(top)->worldPose.position;
        simulation.applyImpulse(top, {2.0f, 0.0f, 0.0f}, before);
        check(!simulation.body(top)->sleeping && !simulation.body(bricks[0])->sleeping,
              "impulse did not wake the connected stack");
        simulation.step();
        check(glm::length(simulation.body(top)->worldPose.position - before) > 0.001f,
              "woken brick did not respond to impulse");
        floorPart->destroy();
        check(!simulation.body(bricks[8])->sleeping, "removing support did not wake sleeping stacks");
        const float height = simulation.body(bricks[8])->worldPose.position.y;
        simulation.step();
        check(simulation.body(bricks[8])->worldPose.position.y < height, "unsupported brick did not fall");
        connection.disconnect();
    }

    void testSleepingImpactAndSettings() {
        World world;
        Simulation simulation{world, {.fixedTimeStep = 1.0f / 300.0f, .substeps = 1,
                                      .solverIterations = 8}};
        auto floor = std::make_unique<Part>(Part::Shape::Box, glm::vec3{20.0f, 1.0f, 20.0f});
        floor->setPosition({0.0f, -0.5f, 0.0f});
        world.addChild(std::move(floor));
        auto box = std::make_unique<Part>();
        Part *boxPart = box.get();
        box->setBodyMode(BodyMode::Dynamic);
        box->setPosition({0.0f, 0.5f, 0.0f});
        world.addChild(std::move(box));
        const BodyHandle boxHandle = simulation.bodyFor(*boxPart).value();
        for (int tick = 0; tick < 450; ++tick) simulation.step();
        check(simulation.body(boxHandle)->sleeping, "box did not sleep at 300 Hz");
        auto projectile = std::make_unique<Part>(Part::Shape::Ball, glm::vec3{0.5f});
        Part *projectilePart = projectile.get();
        projectile->setBodyMode(BodyMode::Dynamic);
        projectile->setPosition({-2.0f, 0.5f, 0.0f});
        world.addChild(std::move(projectile));
        simulation.setLinearVelocity(simulation.bodyFor(*projectilePart).value(), {6.0f, 0.0f, 0.0f});
        for (int tick = 0; tick < 100; ++tick) simulation.step();
        check(!simulation.body(boxHandle)->sleeping && simulation.body(boxHandle)->worldPose.position.x > 0.005f,
              "impact did not wake and move sleeping box");
        auto settings = simulation.settings();
        settings.gravity = {0.0f, 0.0f, 0.0f};
        simulation.setSettings(settings);
        check(!simulation.body(boxHandle)->sleeping, "settings change did not wake bodies");
    }

    void testQueries() {
        World world;
        Simulation simulation{world};
        auto box = std::make_unique<Part>();
        auto *boxPart = box.get();
        boxPart->setPosition({0.0f, 0.0f, -3.0f});
        world.addChild(std::move(box));
        auto sphere = std::make_unique<Part>(Part::Shape::Ball);
        auto *spherePart = sphere.get();
        spherePart->setPosition({0.0f, 0.0f, -5.0f});
        world.addChild(std::move(sphere));
        const BodyHandle boxHandle = simulation.bodyFor(*boxPart).value();
        const BodyHandle sphereHandle = simulation.bodyFor(*spherePart).value();
        const auto hit = simulation.rayCast({0, 0, 0}, {0, 0, -2}, 10.0f);
        check(hit && hit->body == boxHandle && near(hit->distance, 2.5f), "ray did not hit nearest box");
        check(hit->normal.z > 0.99f, "ray hit normal is incorrect");
        const auto ignored = simulation.rayCast({0, 0, 0}, {0, 0, -1}, 10.0f, {.ignore = boxHandle});
        check(ignored && ignored->body == sphereHandle && near(ignored->distance, 4.5f), "ray ignore failed");
        const auto swept = simulation.sweepSphere({0, 0, 0}, 0.25f, {0, 0, -1}, 10.0f);
        check(swept && swept->body == boxHandle && near(swept->distance, 2.25f, 1e-3f),
              "sphere sweep did not hit box at correct distance");
        check(swept->normal.z > 0.99f && near(swept->point.z, -2.5f, 1e-3f),
              "sphere sweep contact point or normal incorrect");
        const auto missed = simulation.sweepSphere({0.8f, 0.8f, 0}, 0.25f, {0, 0, -1}, 10.0f);
        check(!missed, "sphere sweep produced a corner false positive");
        const auto initial = simulation.sweepSphere({0, 0, -3}, 0.25f, {0, 0, -1}, 10.0f);
        check(initial && near(initial->distance, 0.0f), "sphere sweep initial overlap missed");
        const auto overlaps = simulation.overlapSphere({0, 0, -5}, 0.75f);
        check(overlaps.size() == 1 && overlaps.front().body == sphereHandle, "overlap sphere failed");

        auto hull = std::make_unique<PhysicalInstance>();
        Collider hullCollider;
        hullCollider.geometry = Shapes::ConvexHull{{{-1, -1, -1}, {-1, -1, 1}, {-1, 1, -1}, {-1, 1, 1},
                                                     {1, -1, -1}, {1, -1, 1}, {1, 1, -1}, {1, 1, 1}}};
        hull->setColliders({hullCollider});
        auto *hullPart = hull.get();
        hull->setPosition({5.0f, 0.0f, 0.0f});
        world.addChild(std::move(hull));
        const auto hullHit = simulation.rayCast({0, 0, 0}, {1, 0, 0}, 10.0f);
        check(hullHit && hullHit->body == simulation.bodyFor(*hullPart).value() &&
              near(hullHit->distance, 4.0f) && hullHit->normal.x < -0.99f, "convex hull ray failed");
        const auto hullSweep = simulation.sweepSphere({0, 0, 0}, 0.5f, {1, 0, 0}, 10.0f);
        check(hullSweep && hullSweep->body == simulation.bodyFor(*hullPart).value() &&
              near(hullSweep->distance, 3.5f, 1e-3f), "convex hull sweep failed");
        const auto hullOverlap = simulation.overlapSphere({5.7f, 0, 0}, 0.5f);
        check(!hullOverlap.empty(), "convex hull overlap failed");
    }

    void testContinuousSphere() {
        World world;
        // The projectile must travel past the wall within one step to exercise CCD.
        Simulation simulation{world, {.gravity = {0.0f, 0.0f, 0.0f},
                                      .fixedTimeStep = 1.0f / 60.0f, .substeps = 1}};
        auto wall = std::make_unique<Part>(Part::Shape::Box, glm::vec3{0.1f, 10.0f, 10.0f});
        wall->setPosition({2.0f, 0.0f, 0.0f});
        world.addChild(std::move(wall));
        auto projectile = std::make_unique<Part>(Part::Shape::Ball, glm::vec3{0.2f});
        auto *part = projectile.get();
        projectile->setBodyMode(BodyMode::Dynamic);
        projectile->setContinuousCollision(true);
        world.addChild(std::move(projectile));
        const BodyHandle handle = simulation.bodyFor(*part).value();
        simulation.setLinearVelocity(handle, {300.0f, 0.0f, 0.0f});
        simulation.step();
        check(part->worldPosition().x > 1.8f && part->worldPosition().x < 1.86f,
              "continuous sphere did not reach the wall or tunneled through it");
        check(simulation.body(handle)->linearVelocity.x < 0.1f, "continuous sphere did not stop at wall");
    }

    void testKinematicTarget() {
        World world;
        Simulation simulation{world, {.gravity = {0.0f, 0.0f, 0.0f}}};
        auto platform = std::make_unique<Part>(Part::Shape::Box, glm::vec3{1.0f});
        auto *platformPart = platform.get();
        platformPart->setBodyMode(BodyMode::Kinematic);
        world.addChild(std::move(platform));
        auto ball = std::make_unique<Part>(Part::Shape::Ball);
        auto *ballPart = ball.get();
        ballPart->setBodyMode(BodyMode::Dynamic);
        ballPart->setPosition({1.1f, 0.0f, 0.0f});
        world.addChild(std::move(ball));
        const BodyHandle platformHandle = simulation.bodyFor(*platformPart).value();
        const BodyHandle ballHandle = simulation.bodyFor(*ballPart).value();
        simulation.setKinematicTarget(platformHandle, {.position = {0.25f, 0.0f, 0.0f}});
        simulation.step();
        check(near(platformPart->worldPosition().x, 0.25f), "kinematic target did not reach target");
        check(simulation.body(ballHandle)->linearVelocity.x > 0.1f, "kinematic body did not push dynamic body");
        simulation.step();
        check(near(simulation.body(platformHandle)->linearVelocity.x, 0.0f), "kinematic velocity did not stop");

        // Spread over four ticks: an even share each, the target exactly, then still.
        const float turned = 0.4f;
        const PFrame goal{.position = {-0.75f, 0.0f, 0.0f}, .rotation = glm::angleAxis(turned, glm::vec3{0.0f, 1.0f, 0.0f})};
        simulation.setKinematicTarget(platformHandle, goal, 4);
        for (int tick = 1; tick <= 4; ++tick) {
            simulation.step();
            const RigidBody &body = *simulation.body(platformHandle);
            const float share = static_cast<float>(tick) / 4.0f;
            check(near(platformPart->worldPosition().x, 0.25f - share), "spread move is not even");
            check(near(2.0f * std::atan2(body.worldPose.rotation.y, body.worldPose.rotation.w), turned * share), "spread turn is not even");
            check(near(body.linearVelocity.x, -0.25f / simulation.settings().fixedTimeStep, 0.05f), "spread move changes speed");
        }
        check(simulation.body(platformHandle)->worldPose.position == goal.position, "spread move did not end on the target");
        simulation.step();
        check(near(simulation.body(platformHandle)->linearVelocity.x, 0.0f), "spread move did not stop");
        // A new target replaces the rest of the move, and so does posing it.
        simulation.setKinematicTarget(platformHandle, {.position = {5.0f, 0.0f, 0.0f}}, 4);
        simulation.step();
        simulation.setKinematicTarget(platformHandle, {.position = {1.0f, 0.0f, 0.0f}});
        simulation.step();
        simulation.step();
        check(near(platformPart->worldPosition().x, 1.0f), "a new target did not replace a spread move");
        simulation.setKinematicTarget(platformHandle, {.position = {5.0f, 0.0f, 0.0f}}, 4);
        simulation.step();
        platformPart->setPosition({3.0f, 0.0f, 0.0f});
        simulation.step();
        check(near(platformPart->worldPosition().x, 3.0f), "posing did not end a spread move");
    }

    // A listener that moves a second kinematic part while the first is being written
    // back: that part's move starts with the next tick, whole.
    void testKinematicTargetFromListener() {
        for (const unsigned ticks : {1u, 2u}) {
            for (const bool underway : {false, true}) {
                World world;
                Simulation simulation{world, {.gravity = {0.0f, 0.0f, 0.0f}}};
                const auto add = [&](const float z) {
                    auto part = std::make_unique<Part>(Part::Shape::Box, glm::vec3{0.5f});
                    Part *raw = part.get();
                    raw->setBodyMode(BodyMode::Kinematic);
                    raw->setPosition({0.0f, 0.0f, z});
                    world.addChild(std::move(part));
                    return raw;
                };
                Part *first = add(0.0f), *second = add(5.0f);
                const BodyHandle one = simulation.bodyFor(*first).value(), two = simulation.bodyFor(*second).value();
                bool told = false;
                const auto connection = first->WorldPFrameChanged.connect([&](PFrame, PFrame) {
                    if (told) return;
                    told = true;
                    simulation.setKinematicTarget(two, {.position = {3.0f, 0.0f, 5.0f}}, ticks);
                });
                const float start = underway ? 1.0f : 0.0f;
                if (underway) simulation.setKinematicTarget(two, {.position = {2.0f, 0.0f, 5.0f}}, 2);
                simulation.setKinematicTarget(one, {.position = {1.0f, 0.0f, 0.0f}});
                simulation.step();
                check(told, "the listener did not run");
                check(near(second->worldPosition().x, start) && near(second->worldPosition().z, 5.0f),
                      "a move set during writeback changed the tick it was set in");
                for (unsigned tick = 1; tick <= ticks; ++tick) {
                    simulation.step();
                    const float share = static_cast<float>(tick) / static_cast<float>(ticks);
                    check(near(second->worldPosition().x, start + (3.0f - start) * share), "a move set during writeback lost a tick");
                }
                simulation.step();
                check(near(second->worldPosition().x, 3.0f) && near(simulation.body(two)->linearVelocity.x, 0.0f),
                      "a move set during writeback did not end");
            }
        }
        // Posed by a listener during writeback: it stays where it was put.
        World world;
        Simulation simulation{world, {.gravity = {0.0f, 0.0f, 0.0f}}};
        auto a = std::make_unique<Part>(), b = std::make_unique<Part>();
        Part *first = a.get(), *second = b.get();
        for (Part *part : {first, second}) part->setBodyMode(BodyMode::Kinematic);
        second->setPosition({0.0f, 0.0f, 9.0f});
        world.addChild(std::move(a));
        world.addChild(std::move(b));
        const auto connection = first->WorldPFrameChanged.connect([&](PFrame, PFrame) { second->setPosition({7.0f, 0.0f, 9.0f}); });
        simulation.setKinematicTarget(simulation.bodyFor(*second).value(), {.position = {4.0f, 0.0f, 9.0f}}, 4);
        simulation.setKinematicTarget(simulation.bodyFor(*first).value(), {.position = {1.0f, 0.0f, 0.0f}});
        for (int tick = 0; tick < 3; ++tick) simulation.step();
        check(near(second->worldPosition().x, 7.0f), "posing during writeback did not end the move");
    }

    void testLifecycleAndStepping() {
        World world;
        Simulation simulation{world};
        auto floor = std::make_unique<Part>(Part::Shape::Box, glm::vec3{20.0f, 1.0f, 20.0f});
        floor->setPosition({0.0f, -0.5f, 0.0f});
        world.addChild(std::move(floor));

        auto dynamic = std::make_unique<Part>(Part::Shape::Ball);
        Part *ball = dynamic.get();
        ball->setBodyMode(BodyMode::Dynamic);
        ball->setPosition({0.0f, 3.0f, 0.0f});
        world.addChild(std::move(dynamic));
        check(simulation.bodyCount() == 2, "body tracking failed");
        const BodyHandle handle = simulation.bodyFor(*ball).value();
        for (int i = 0; i < 240; ++i)
            simulation.step();
        check(near(ball->worldPosition().y, 0.5f, 0.05f), "ball did not settle on floor");
        check(near(simulation.body(handle)->worldPose.position.y, ball->worldPosition().y),
              "body pose was not synchronized");

        ball->setSize({2.0f, 2.0f, 2.0f});
        check(simulation.bodyFor(*ball) == handle, "body handle changed after property update");
        check(near(std::get<Shapes::Sphere>(simulation.body(handle)->colliders.front().geometry).radius, 1.0f),
              "collider was not updated after size change");
        ball->setPosition({0.0f, 4.0f, 0.0f});
        check(near(simulation.body(handle)->worldPose.position.y, 4.0f), "teleport was not synchronized");
        ball->destroy();
        check(simulation.bodyCount() == 1 && simulation.body(handle) == nullptr,
              "destroyed body was not removed");
    }
}

int main() {
    try {
        testStaticBroadphase();
        testWorkerCompletion();
        testCollisionPairs();
        testSelfCollisionFilter();
        testCapsuleBoxClosestPoint();
        testContactImpulseAndFriction();
        testLifecycleAndStepping();
        testReparentingAndNestedBodies();
        testKinematicTarget();
        testKinematicTargetFromListener();
        testContinuousSphere();
        testQueries();
        testBoxStack();
        testPropertyChangeKeepsSolverIndex();
        testShowcaseRestingStacks(1.0f / 60.0f, 4);
        testShowcaseRestingStacks(1.0f / 300.0f, 1);
        testSleepingImpactAndSettings();
        testParallelParity();
        testBroadphaseSimdParity();
        testConvexContacts();
        testConvexAgainstBoxReference();
        testContactEvents();
        testDrawnBetweenTicks();
    } catch (const std::exception &error) {
        std::cerr << "PhysicsTest: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
