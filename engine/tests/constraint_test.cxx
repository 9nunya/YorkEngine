#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>

#include "engine/core/world/world.hxx"
#include "engine/physics/instances/attachment.hxx"
#include "engine/physics/instances/constraints/ball_socket_constraint.hxx"
#include "engine/physics/instances/constraints/hinge_constraint.hxx"
#include "engine/physics/instances/constraints/motor_constraint.hxx"
#include "engine/physics/instances/constraints/prismatic_constraint.hxx"
#include "engine/physics/instances/constraints/spring_constraint.hxx"
#include "engine/physics/instances/constraints/weld_constraint.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/render/part_instance.hxx"

namespace {
    using namespace york::engine;
    using namespace york::engine::physics;

    void check(bool condition, const char *message) {
        if (!condition) throw std::runtime_error(message);
    }

    void testWeldAndEndpointLifecycle() {
        World world;
        Simulation simulation{world, {.gravity = {0.0f, 0.0f, 0.0f},
                                      .fixedTimeStep = 1.0f / 60.0f, .substeps = 4}};
        auto anchor = std::make_unique<Part>();
        auto attachmentA = std::make_unique<Attachment>();
        auto *a = attachmentA.get();
        anchor->addChild(std::move(attachmentA));
        world.addChild(std::move(anchor));

        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({2.0f, 0.0f, 0.0f});
        auto attachmentB = std::make_unique<Attachment>();
        auto *b = attachmentB.get();
        b->setPosition({-2.0f, 0.0f, 0.0f});
        moving->addChild(std::move(attachmentB));
        world.addChild(std::move(moving));
        const auto handle = simulation.bodyFor(*body).value();

        auto weld = std::make_unique<WeldConstraint>();
        auto *joint = weld.get();
        joint->setAttachments(a, b);
        world.addChild(std::move(weld));
        simulation.setLinearVelocity(handle, {2.0f, 0.0f, 0.0f});
        for (int i = 0; i < 30; ++i) simulation.step();
        check(simulation.diagnostics().activeConstraints == 1, "weld was not tracked");
        check(std::abs(body->worldPosition().x - 2.0f) < 0.1f,
              "weld did not hold its attachment anchors together");

        joint->setEnabled(false);
        simulation.setLinearVelocity(handle, {2.0f, 0.0f, 0.0f});
        for (int i = 0; i < 10; ++i) simulation.step();
        check(body->worldPosition().x > 2.2f, "disabled weld still constrained motion");
        check(simulation.diagnostics().activeConstraints == 0, "disabled weld was still active");
        joint->setEnabled(true);
        for (int i = 0; i < 60; ++i) simulation.step();
        check(simulation.diagnostics().activeConstraints == 1 &&
              std::abs(body->worldPosition().x - 2.0f) < 0.1f,
              "re-enabled weld did not resume solving");

        b->destroy();
        check(joint->attachmentB() == nullptr, "destroyed attachment was not cleared");
        joint->setEnabled(true);
        simulation.step();
        body->destroy();
        simulation.step();
    }

    void testWeldGravityAndImpulse() {
        World world;
        Simulation simulation{world, {.fixedTimeStep = 1.0f / 60.0f, .substeps = 4}};
        auto fixed = std::make_unique<Part>();
        fixed->setPosition({0, 5, 0});
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        first->setPosition({1, 0, 0});
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({2, 4, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({-1, 1, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto weld = std::make_unique<WeldConstraint>();
        weld->setAttachments(a, b);
        world.addChild(std::move(weld));
        const auto handle = simulation.bodyFor(*body).value();
        simulation.applyImpulse(handle, {0, 0, 1}, body->worldPosition());
        for (int index = 0; index < 120; ++index) simulation.step();
        check(glm::length(a->worldPosition() - b->worldPosition()) < 0.1f,
              "offset weld failed under gravity and impulse");
        check(std::abs(body->worldPFrame().rotation.w) > 0.99f,
              "offset weld failed to resist rotation");
    }

    void testBreakEvent(float separation = 2.0f) {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 4}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({separation, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({-separation, 0, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto weld = std::make_unique<WeldConstraint>();
        auto *joint = weld.get();
        joint->setAttachments(a, b);
        joint->setBreakThresholds(0.1f, 100000.0f);
        int breaks = 0;
        auto connection = joint->Broken.connect([&] { ++breaks; });
        world.addChild(std::move(weld));
        simulation.setLinearVelocity(simulation.bodyFor(*body).value(), {4, 0, 0});
        simulation.step();
        check(breaks == 1 && !joint->enabled(), "broken event was not fired once and disabled");
        check(simulation.diagnostics().brokenConstraints == 1, "broken constraint was not counted");
        if (separation < 1.0f)
            check(simulation.diagnostics().contactPoints > 0, "broken weld still suppressed later substeps");
        simulation.step();
        check(breaks == 1, "broken event fired again");
        connection.disconnect();
    }

    void testCollisionFiltering() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 1}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({0.8f, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({-0.8f, 0, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto jointOwner = std::make_unique<BallSocketConstraint>();
        auto *joint = jointOwner.get();
        joint->setAttachments(a, b);
        world.addChild(std::move(jointOwner));
        int contacts = 0;
        auto connection = simulation.ContactBegin.connect([&](ContactEvent) { ++contacts; });
        simulation.step();
        check(simulation.diagnostics().contactPoints == 0 && contacts == 0,
              "connected collision was not suppressed");
        joint->setCollideConnected(true);
        simulation.step();
        check(simulation.diagnostics().contactPoints > 0 && contacts == 1,
              "enabled connected collision did not produce contact");
        joint->setCollideConnected(false);
        simulation.step();
        check(simulation.diagnostics().contactPoints == 0, "connected collision was not suppressed again");
        connection.disconnect();
    }

    // The attachments are 3 m from the body's centre, so the limit row works
    // against the rotation lock: the default two iterations are too few for it
    // to hold, and what is checked here is the constraint, not that setting.
    void testPrismaticLimitsAndMotor() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 4,
                                     .solverIterations = 16}};
        auto fixed = std::make_unique<Part>();
        auto aOwner = std::make_unique<Attachment>();
        auto *a = aOwner.get();
        fixed->addChild(std::move(aOwner));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({0, 3, 0});
        auto bOwner = std::make_unique<Attachment>();
        auto *b = bOwner.get();
        b->setPosition({0, -3, 0});
        moving->addChild(std::move(bOwner));
        world.addChild(std::move(moving));
        auto slider = std::make_unique<PrismaticConstraint>();
        auto *joint = slider.get();
        joint->setAttachments(a, b);
        joint->setLimits(true, -0.25f, 0.25f);
        joint->setMotor(true, 2.0f, 100.0f);
        world.addChild(std::move(slider));
        for (int i = 0; i < 120; ++i) simulation.step();
        check(body->worldPosition().x > 0.15f && body->worldPosition().x < 0.3f,
              "prismatic motor did not respect travel limit");
        check(std::abs(body->worldPosition().y - 3.0f) < 0.1f,
              "prismatic constraint did not lock transverse motion");
        joint->setMotor(true, -2.0f, 100.0f);
        for (int i = 0; i < 120; ++i) simulation.step();
        check(body->worldPosition().x > -0.3f && body->worldPosition().x < -0.15f,
              "prismatic motor did not respect lower limit");
    }

    void testHingeLimitsAndMotor() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 4}};
        auto fixed = std::make_unique<Part>();
        auto aOwner = std::make_unique<Attachment>();
        auto *a = aOwner.get();
        fixed->addChild(std::move(aOwner));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({3, 0, 0});
        auto bOwner = std::make_unique<Attachment>();
        auto *b = bOwner.get();
        b->setPosition({-3, 0, 0});
        moving->addChild(std::move(bOwner));
        world.addChild(std::move(moving));
        auto hinge = std::make_unique<HingeConstraint>();
        auto *joint = hinge.get();
        joint->setAttachments(a, b);
        joint->setLimits(true, -0.3f, 0.3f);
        joint->setMotor(true, 2.0f, 100.0f);
        world.addChild(std::move(hinge));
        for (int i = 0; i < 120; ++i) simulation.step();
        const auto rotation = body->worldPFrame().rotation;
        const float angle = 2.0f * std::atan2(rotation.x, rotation.w);
        check(angle > 0.2f && angle < 0.36f, "hinge motor did not respect angular limit");
        joint->setMotor(true, -2.0f, 100.0f);
        for (int i = 0; i < 120; ++i) simulation.step();
        const auto lowerRotation = body->worldPFrame().rotation;
        const float lowerAngle = 2.0f * std::atan2(lowerRotation.x, lowerRotation.w);
        check(lowerAngle < -0.2f && lowerAngle > -0.36f, "hinge motor did not respect lower angular limit");
    }

    void testSpringAndMotor() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 4}};
        auto fixed = std::make_unique<Part>();
        auto aOwner = std::make_unique<Attachment>();
        auto *a = aOwner.get();
        fixed->addChild(std::move(aOwner));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({3, 0, 0});
        auto bOwner = std::make_unique<Attachment>();
        auto *b = bOwner.get();
        moving->addChild(std::move(bOwner));
        world.addChild(std::move(moving));
        auto spring = std::make_unique<SpringConstraint>();
        auto *springJoint = spring.get();
        spring->setAttachments(a, b);
        spring->setSpring(2.0f, 20.0f, 8.0f, 100.0f);
        world.addChild(std::move(spring));
        for (int i = 0; i < 180; ++i) simulation.step();
        check(std::abs(body->worldPosition().x - 2.0f) < 0.15f, "spring did not settle near rest length");
        springJoint->destroy();
        auto motor = std::make_unique<MotorConstraint>();
        auto *motorJoint = motor.get();
        motor->setAttachments(a, b);
        motor->setTarget({.position = {3, 0, 0}});
        motor->setLimits(0.0f, 0.0f);
        world.addChild(std::move(motor));
        const float initial = body->worldPosition().x;
        for (int i = 0; i < 30; ++i) simulation.step();
        check(std::abs(body->worldPosition().x - initial) < 0.03f, "zero-force motor moved body");
        motorJoint->setLimits(100.0f, 100.0f);
        motorJoint->setTarget({.position = {3, 0, 0},
                               .rotation = glm::angleAxis(0.4f, glm::vec3{1, 0, 0})});
        for (int i = 0; i < 120; ++i) simulation.step();
        check(std::abs(body->worldPosition().x - 3.0f) < 0.1f, "motor did not reach target");
        const glm::quat rotation = body->worldPFrame().rotation;
        check(std::abs(2.0f * std::atan2(rotation.x, rotation.w) - 0.4f) < 0.1f,
              "motor did not reach target orientation");
    }

    void testSpringOffCenterAndCompression() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 1}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({2, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({0, 0.4f, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        const auto handle = simulation.bodyFor(*body).value();
        auto spring = std::make_unique<SpringConstraint>();
        auto *joint = spring.get();
        spring->setAttachments(a, b);
        spring->setSpring(1.0f, 10.0f, 0.0f, 1.0f);
        world.addChild(std::move(spring));
        simulation.step();
        const auto *state = simulation.body(handle);
        check(state->linearVelocity.x < 0.0f && std::abs(state->angularVelocity.z) > 0.001f,
              "off-center spring did not pull and rotate body");
        check(simulation.diagnostics().maxConstraintForce <= 1.001f, "spring exceeded force cap");
        body->setPosition({0.5f, 0, 0});
        simulation.setLinearVelocity(handle, {0, 0, 0});
        simulation.setAngularVelocity(handle, {0, 0, 0});
        joint->setSpring(2.0f, 10.0f, 0.0f, 10.0f);
        simulation.step();
        check(simulation.body(handle)->linearVelocity.x > 0.0f, "compressed spring did not push");
    }

    void testBallSocketLimits() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 4}};
        auto fixed = std::make_unique<Part>();
        auto aOwner = std::make_unique<Attachment>();
        auto *a = aOwner.get();
        fixed->addChild(std::move(aOwner));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({3, 0, 0});
        moving->setRotation(glm::angleAxis(0.6f, glm::vec3{0, 1, 0}));
        auto bOwner = std::make_unique<Attachment>();
        auto *b = bOwner.get();
        b->setPosition(glm::inverse(body->worldPFrame().rotation) * glm::vec3{-3, 0, 0});
        moving->addChild(std::move(bOwner));
        world.addChild(std::move(moving));
        auto socket = std::make_unique<BallSocketConstraint>();
        socket->setAttachments(a, b);
        socket->setLimits(true, 0.2f, -0.2f, 0.2f);
        world.addChild(std::move(socket));
        for (int i = 0; i < 120; ++i) simulation.step();
        const glm::vec3 axis = body->worldPFrame().rotation * glm::vec3{1, 0, 0};
        const float swing = std::acos(glm::clamp(axis.x, -1.0f, 1.0f));
        check(swing < 0.25f, "ball socket swing exceeded cone");
    }

    void testBallSocketTwistLimit() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 4}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({3, 0, 0});
        moving->setRotation(glm::angleAxis(0.6f, glm::vec3{1, 0, 0}));
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({-3, 0, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto socket = std::make_unique<BallSocketConstraint>();
        socket->setAttachments(a, b);
        socket->setLimits(true, 0.5f, -0.2f, 0.2f);
        world.addChild(std::move(socket));
        for (int i = 0; i < 120; ++i) simulation.step();
        const auto q = body->worldPFrame().rotation;
        check(std::abs(2.0f * std::atan2(q.x, q.w)) < 0.25f,
              "ball socket twist exceeded limit");
    }

    void testPrismaticLocksRotation() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 4}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({0, 3, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({0, -3, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto slider = std::make_unique<PrismaticConstraint>();
        slider->setAttachments(a, b);
        world.addChild(std::move(slider));
        const auto handle = simulation.bodyFor(*body).value();
        simulation.setLinearVelocity(handle, {1, 1, 0});
        simulation.setAngularVelocity(handle, {0, 1, 0});
        for (int i = 0; i < 60; ++i) simulation.step();
        check(body->worldPosition().x > 0.5f, "prismatic constraint locked its free axis");
        check(std::abs(body->worldPosition().y - 3.0f) < 0.1f, "prismatic constraint allowed transverse motion");
        check(std::abs(body->worldPFrame().rotation.w) > 0.99f, "prismatic constraint allowed rotation");
    }

    void testHingeLockedAxes() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 4}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({3, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({-3, 0, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto hinge = std::make_unique<HingeConstraint>();
        hinge->setAttachments(a, b);
        world.addChild(std::move(hinge));
        simulation.setAngularVelocity(simulation.bodyFor(*body).value(), {1, 1, 0});
        for (int i = 0; i < 60; ++i) simulation.step();
        const glm::quat rotation = body->worldPFrame().rotation;
        const glm::vec3 axis = rotation * glm::vec3{1, 0, 0};
        check(std::abs(rotation.x) > 0.1f, "hinge did not allow rotation about its axis");
        check(glm::length(axis - glm::vec3{1, 0, 0}) < 0.05f, "hinge did not lock off-axis rotation");
        check(glm::length(a->worldPosition() - b->worldPosition()) < 0.05f, "hinge anchors separated");
    }

    void testFreeBallSocketRotation() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 4}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({3, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({-3, 0, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto socket = std::make_unique<BallSocketConstraint>();
        socket->setAttachments(a, b);
        world.addChild(std::move(socket));
        simulation.setAngularVelocity(simulation.bodyFor(*body).value(), {1, 0, 0});
        for (int i = 0; i < 60; ++i) simulation.step();
        check(std::abs(body->worldPFrame().rotation.x) > 0.2f, "free ball socket prevented rotation");
        check(glm::length(a->worldPosition() - b->worldPosition()) < 0.05f,
              "free ball socket anchors separated");
        check(simulation.diagnostics().maxAngularError < 0.01f,
              "diagnostics counted free ball socket rotation as error");
    }

    void testMotorUnderContact() {
        World world;
        Simulation simulation{world, {.fixedTimeStep = 1.0f / 60.0f, .substeps = 8}};
        auto floor = std::make_unique<Part>(Part::Shape::Box, glm::vec3{20, 1, 20});
        floor->setPosition({0, -0.5f, 0});
        world.addChild(std::move(floor));
        auto support = std::make_unique<Part>();
        support->setPosition({0, 2, 0});
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        support->addChild(std::move(first));
        world.addChild(std::move(support));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({2, 0.5f, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto motor = std::make_unique<MotorConstraint>();
        motor->setAttachments(a, b);
        motor->setTarget({.position = {2, -1.5f, 0}});
        motor->setLimits(100.0f, 100.0f);
        world.addChild(std::move(motor));
        bool touchedFloor = false;
        auto contact = simulation.ContactBegin.connect([&](ContactEvent) { touchedFloor = true; });
        for (int i = 0; i < 120; ++i) simulation.step();
        check(touchedFloor && std::isfinite(body->worldPosition().y) &&
              body->worldPosition().y > 0.35f && body->worldPosition().y < 0.7f,
              "target motor became unstable under floor contact");
        contact.disconnect();
    }

    void testMotorForceAndTorqueCaps() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 2}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({3, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto motor = std::make_unique<MotorConstraint>();
        motor->setAttachments(a, b);
        motor->setTarget({.position = {4, 0, 0},
                          .rotation = glm::angleAxis(0.5f, glm::vec3{1, 0, 0})});
        motor->setLimits(0.5f, 0.25f);
        world.addChild(std::move(motor));
        simulation.step();
        check(simulation.diagnostics().maxConstraintForce <= 0.501f,
              "motor exceeded force cap");
        check(simulation.diagnostics().maxConstraintTorque <= 0.251f,
              "motor exceeded torque cap");
    }

    // A hand-sized body on a strongly damped motor. Explicit damping would
    // reverse sign every substep here (damping * dt / inertia is about 7 around
    // the hinge and 30 around the long axis) and chatter at the torque cap.
    void testMotorDampingOnLightBody() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 300.0f, .substeps = 8}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setSize({0.035f, 0.17f, 0.085f});
        moving->setMass(0.5f);
        moving->setPosition({0, -0.085f, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({0, 0.085f, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto motor = std::make_unique<MotorConstraint>();
        motor->setAttachments(a, b);
        motor->setResponse(180.0f, 25.0f);
        motor->setLimits(250.0f, 35.0f);
        motor->setTarget({.rotation = glm::angleAxis(0.4f, glm::vec3{1, 0, 0})});
        world.addChild(std::move(motor));
        float settledTorque = 0.0f;
        for (int i = 0; i < 300; ++i) {
            simulation.step();
            if (i >= 240) settledTorque = std::max(settledTorque, simulation.diagnostics().maxConstraintTorque);
        }
        const glm::quat rotation = body->worldPFrame().rotation;
        check(std::abs(2.0f * std::atan2(rotation.x, rotation.w) - 0.4f) < 0.05f,
              "damped motor did not settle on its target");
        check(settledTorque < 1.0f, "damped motor chattered on a light body");
    }

    void testWakeAndCallbackDestruction() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 2}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({2, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({-2, 0, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        const auto handle = simulation.bodyFor(*body).value();
        for (int i = 0; i < 60; ++i) simulation.step();
        check(simulation.body(handle)->sleeping, "idle body did not sleep");
        auto weld = std::make_unique<WeldConstraint>();
        auto *joint = weld.get();
        weld->setAttachments(a, b);
        world.addChild(std::move(weld));
        check(!simulation.body(handle)->sleeping, "adding a constraint did not wake body");
        simulation.step();
        joint->setBreakThresholds(0.0f, 0.0f);
        auto connection = joint->Broken.connect([&] { body->destroy(); });
        simulation.setLinearVelocity(handle, {3, 0, 0});
        simulation.step();
        check(simulation.body(handle) == nullptr, "break callback did not destroy body");
        simulation.step();
        connection.disconnect();
    }

    glm::vec3 simulateChain(unsigned workers, bool simd, unsigned substeps) {
        World world;
        Simulation simulation{world, {.fixedTimeStep = 1.0f / 60.0f, .substeps = substeps,
                                      .workerCount = workers, .useSimd = simd}};
        auto floor = std::make_unique<Part>(Part::Shape::Box, glm::vec3{20, 1, 20});
        floor->setPosition({0, -0.5f, 0});
        world.addChild(std::move(floor));
        auto support = std::make_unique<Part>();
        support->setPosition({0, 5, 0});
        auto firstAttachment = std::make_unique<Attachment>();
        auto *previous = firstAttachment.get();
        firstAttachment->setPosition({0, -0.5f, 0});
        support->addChild(std::move(firstAttachment));
        world.addChild(std::move(support));
        Part *last = nullptr;
        for (int index = 0; index < 3; ++index) {
            auto link = std::make_unique<Part>();
            last = link.get();
            link->setBodyMode(BodyMode::Dynamic);
            link->setPosition({0, 4.0f - index, 0});
            auto top = std::make_unique<Attachment>();
            auto *topPtr = top.get();
            top->setPosition({0, 0.5f, 0});
            link->addChild(std::move(top));
            auto bottom = std::make_unique<Attachment>();
            auto *bottomPtr = bottom.get();
            bottom->setPosition({0, -0.5f, 0});
            link->addChild(std::move(bottom));
            world.addChild(std::move(link));
            auto socket = std::make_unique<BallSocketConstraint>();
            socket->setAttachments(previous, topPtr);
            world.addChild(std::move(socket));
            previous = bottomPtr;
        }
        simulation.setLinearVelocity(simulation.bodyFor(*last).value(), {1.0f, 0, 0});
        for (int index = 0; index < 120; ++index) simulation.step();
        check(simulation.diagnostics().activeConstraints == 3, "chain lost a constraint");
        check(std::isfinite(last->worldPosition().x) && last->worldPosition().y > 0.2f,
              "chain produced an invalid pose");
        return last->worldPosition();
    }

    float simulateSpring(unsigned substeps, float damping, int ticks) {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = substeps}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({3, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto spring = std::make_unique<SpringConstraint>();
        spring->setAttachments(a, b);
        spring->setSpring(2.0f, 10.0f, damping, 100.0f);
        world.addChild(std::move(spring));
        for (int index = 0; index < ticks; ++index) simulation.step();
        const RigidBody *state = simulation.body(simulation.bodyFor(*body).value());
        const float extension = body->worldPosition().x - 2.0f;
        return 0.5f * 10.0f * extension * extension +
               0.5f * state->massProperties.mass * glm::dot(state->linearVelocity, state->linearVelocity);
    }

    float simulateHingeMotor(unsigned substeps) {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = substeps}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({3, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({-3, 0, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto hinge = std::make_unique<HingeConstraint>();
        hinge->setAttachments(a, b);
        hinge->setMotor(true, 1.0f, 1.0f);
        world.addChild(std::move(hinge));
        for (int index = 0; index < 30; ++index) simulation.step();
        const auto q = body->worldPFrame().rotation;
        return 2.0f * std::atan2(q.x, q.w);
    }

    void testJointChainWithContactAndMassRatios() {
        World world;
        Simulation simulation{world, {.fixedTimeStep = 1.0f / 60.0f, .substeps = 8}};
        auto floor = std::make_unique<Part>(Part::Shape::Box, glm::vec3{20, 1, 20});
        floor->setPosition({0, -0.5f, 0});
        world.addChild(std::move(floor));
        auto support = std::make_unique<Part>();
        support->setPosition({0, 2.5f, 0});
        auto top = std::make_unique<Attachment>();
        auto *previous = top.get();
        top->setPosition({0, -0.5f, 0});
        support->addChild(std::move(top));
        world.addChild(std::move(support));
        Part *last = nullptr;
        for (int index = 0; index < 2; ++index) {
            auto link = std::make_unique<Part>();
            last = link.get();
            link->setBodyMode(BodyMode::Dynamic);
            link->setMass(index == 0 ? 5.0f : 1.0f);
            link->setPosition({0, 1.5f - index, 0});
            auto above = std::make_unique<Attachment>();
            auto *abovePtr = above.get();
            above->setPosition({0, 0.5f, 0});
            link->addChild(std::move(above));
            auto below = std::make_unique<Attachment>();
            auto *belowPtr = below.get();
            below->setPosition({0, -0.5f, 0});
            link->addChild(std::move(below));
            world.addChild(std::move(link));
            auto socket = std::make_unique<BallSocketConstraint>();
            socket->setAttachments(previous, abovePtr);
            world.addChild(std::move(socket));
            previous = belowPtr;
        }
        simulation.setLinearVelocity(simulation.bodyFor(*last).value(), {1.0f, -1.0f, 0});
        bool touchedFloor = false;
        auto contact = simulation.ContactBegin.connect([&](ContactEvent) { touchedFloor = true; });
        for (int index = 0; index < 120; ++index) simulation.step();
        check(touchedFloor, "jointed chain never contacted the floor");
        check(std::isfinite(last->worldPosition().y) && last->worldPosition().y > 0.35f,
              "contact destabilized the jointed chain");
        check(simulation.diagnostics().activeConstraints == 2 && simulation.diagnostics().maxAnchorError < 0.15f,
              "contact caused excessive joint error");
        contact.disconnect();
    }

    void testTranslatedHighMassRatioChain() {
        World world;
        Simulation simulation{world, {.gravity = {0, -9.81f, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 8}};
        auto support = std::make_unique<Part>();
        support->setPosition({100, 10, -100});
        auto top = std::make_unique<Attachment>();
        auto *previous = top.get();
        top->setPosition({0, -0.5f, 0});
        support->addChild(std::move(top));
        world.addChild(std::move(support));
        Part *last = nullptr;
        for (int index = 0; index < 3; ++index) {
            auto link = std::make_unique<Part>();
            last = link.get();
            link->setBodyMode(BodyMode::Dynamic);
            link->setMass(index == 1 ? 10.0f : 1.0f);
            link->setPosition({100, 9.0f - index, -100});
            auto above = std::make_unique<Attachment>();
            auto *abovePtr = above.get();
            above->setPosition({0, 0.5f, 0});
            link->addChild(std::move(above));
            auto below = std::make_unique<Attachment>();
            auto *belowPtr = below.get();
            below->setPosition({0, -0.5f, 0});
            link->addChild(std::move(below));
            world.addChild(std::move(link));
            auto joint = std::make_unique<BallSocketConstraint>();
            joint->setAttachments(previous, abovePtr);
            world.addChild(std::move(joint));
            previous = belowPtr;
        }
        for (int index = 0; index < 120; ++index) simulation.step();
        check(std::isfinite(last->worldPosition().y) && last->worldPosition().y > 6.0f,
              "translated high-mass-ratio chain became unstable");
        check(simulation.diagnostics().maxAnchorError < 0.1f, "high-mass-ratio chain anchor drifted");
    }

    void testSpringDampingAndSubsteps() {
        const float initialEnergy = 5.0f;
        const float damped = simulateSpring(4, 3.0f, 60);
        const float undamped = simulateSpring(4, 0.0f, 60);
        check(damped < initialEnergy && damped < undamped, "spring damping did not reduce energy");
        const float single = simulateSpring(1, 3.0f, 60);
        const float many = simulateSpring(8, 3.0f, 60);
        check(std::abs(single - many) < 0.2f, "spring energy diverged across substeps");
        check(std::abs(simulateHingeMotor(1) - simulateHingeMotor(8)) < 0.05f,
              "hinge motor diverged across substeps");
    }

    void testChainParity() {
        const glm::vec3 scalar = simulateChain(1, false, 4);
        const glm::vec3 parallel = simulateChain(4, true, 4);
        check(glm::length(scalar - parallel) < 0.02f, "joint chain worker/SIMD parity failed");
        const glm::vec3 substeps = simulateChain(1, false, 8);
        check(glm::length(scalar - substeps) < 0.5f, "joint chain substep behavior diverged");
    }

    // Two free ragdoll-like chains (all-dynamic joints, a motor, a zero spring)
    // falling onto a floor: with joints the velocity solve splits into one
    // island per chain across workers, which must match one worker exactly.
    std::vector<glm::vec3> simulateFreeChains(unsigned workers) {
        World world;
        Simulation simulation{world, {.fixedTimeStep = 1.0f / 120.0f, .substeps = 4, .workerCount = workers}};
        auto floor = std::make_unique<Part>(Part::Shape::Box, glm::vec3{40, 1, 40});
        floor->setPosition({0, -0.5f, 0});
        world.addChild(std::move(floor));
        std::vector<Part *> links;
        for (int chain = 0; chain < 2; ++chain) {
            Attachment *previous = nullptr;
            Attachment *firstTop = nullptr;
            for (int index = 0; index < 4; ++index) {
                auto link = std::make_unique<Part>();
                links.push_back(link.get());
                link->setBodyMode(BodyMode::Dynamic);
                link->setPosition({chain * 6.0f, 4.5f - index * 1.05f, 0.1f * index});
                auto top = std::make_unique<Attachment>();
                auto *topPtr = top.get();
                top->setPosition({0, 0.5f, 0});
                link->addChild(std::move(top));
                auto bottom = std::make_unique<Attachment>();
                auto *bottomPtr = bottom.get();
                bottom->setPosition({0, -0.5f, 0});
                link->addChild(std::move(bottom));
                world.addChild(std::move(link));
                if (previous) {
                    auto socket = std::make_unique<BallSocketConstraint>();
                    socket->setAttachments(previous, topPtr);
                    world.addChild(std::move(socket));
                    auto motor = std::make_unique<MotorConstraint>();
                    motor->setAttachments(previous, topPtr);
                    motor->setResponse(200.0f, 10.0f);
                    world.addChild(std::move(motor));
                } else {
                    firstTop = topPtr;
                }
                previous = bottomPtr;
            }
            auto marker = std::make_unique<SpringConstraint>();
            marker->setAttachments(firstTop, previous);
            marker->setSpring(0.0f, 0.0f, 0.0f, 0.0f);
            world.addChild(std::move(marker));
        }
        simulation.setLinearVelocity(simulation.bodyFor(*links.back()).value(), {1.5f, 0, 0});
        for (int index = 0; index < 240; ++index) simulation.step();
        std::vector<glm::vec3> positions;
        for (Part *link : links) positions.push_back(link->worldPosition());
        return positions;
    }

    void testFreeChainIslandParity() {
        const auto serial = simulateFreeChains(1);
        const auto parallel = simulateFreeChains(4);
        for (std::size_t index = 0; index < serial.size(); ++index) {
            check(std::isfinite(serial[index].x), "free chain produced an invalid pose");
            check(serial[index] == parallel[index], "joint islands on workers diverged from one worker");
        }
    }

    void testNestedRotatedFrames() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 4}};
        auto fixed = std::make_unique<Part>();
        fixed->setRotation(glm::angleAxis(0.5f, glm::vec3{0, 0, 1}));
        auto nested = std::make_unique<PositionalInstance>();
        nested->setPosition({1, 0, 0});
        nested->setRotation(glm::angleAxis(0.2f, glm::vec3{0, 0, 1}));
        auto aOwner = std::make_unique<Attachment>();
        auto *a = aOwner.get();
        nested->addChild(std::move(aOwner));
        fixed->addChild(std::move(nested));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({3, 0, 0});
        auto bOwner = std::make_unique<Attachment>();
        auto *b = bOwner.get();
        b->setLocalPFrame(compose(body->worldPFrame().inverse(), a->worldPFrame()));
        moving->addChild(std::move(bOwner));
        world.addChild(std::move(moving));
        auto weld = std::make_unique<WeldConstraint>();
        weld->setAttachments(a, b);
        world.addChild(std::move(weld));
        simulation.setLinearVelocity(simulation.bodyFor(*body).value(), {0, 2, 0});
        for (int i = 0; i < 120; ++i) simulation.step();
        check(glm::length(a->worldPosition() - b->worldPosition()) < 0.05f,
              "nested rotated weld anchors drifted apart");
    }

    void testTeleportInvalidatesSolverState() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 4}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({3, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({-3, 0, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto weld = std::make_unique<WeldConstraint>();
        weld->setAttachments(a, b);
        world.addChild(std::move(weld));
        const auto handle = simulation.bodyFor(*body).value();
        simulation.setLinearVelocity(handle, {4, 0, 0});
        for (int i = 0; i < 30; ++i) simulation.step();
        body->setPosition({4, 0, 0});
        b->setPosition({-4, 0, 0});
        simulation.setLinearVelocity(handle, {0, 0, 0});
        simulation.setAngularVelocity(handle, {0, 0, 0});
        simulation.step();
        check(glm::length(simulation.body(handle)->linearVelocity) < 0.01f,
              "teleport and frame update caused a stale launch impulse");
    }

    void testMovingKinematicAnchor() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 4}};
        auto platform = std::make_unique<Part>();
        auto *platformPtr = platform.get();
        platform->setBodyMode(BodyMode::Kinematic);
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        platform->addChild(std::move(first));
        world.addChild(std::move(platform));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({3, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({-3, 0, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto weld = std::make_unique<WeldConstraint>();
        weld->setAttachments(a, b);
        world.addChild(std::move(weld));
        simulation.setKinematicTarget(simulation.bodyFor(*platformPtr).value(), {.position = {0.2f, 0, 0}});
        for (int i = 0; i < 30; ++i) simulation.step();
        check(std::abs(body->worldPosition().x - 3.2f) < 0.1f,
              "weld failed to follow moving kinematic anchor");
    }

    void testConnectedSphereCcdFiltering() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 1}};
        auto fixed = std::make_unique<Part>(Part::Shape::Box, glm::vec3{0.1f, 10, 10});
        fixed->setPosition({2, 0, 0});
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>(Part::Shape::Ball, glm::vec3{0.2f});
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setContinuousCollision(true);
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto spring = std::make_unique<SpringConstraint>();
        spring->setAttachments(a, b);
        spring->setSpring(0, 0, 0, 0);
        world.addChild(std::move(spring));
        const auto handle = simulation.bodyFor(*body).value();
        simulation.setLinearVelocity(handle, {300, 0, 0});
        simulation.step();
        check(body->worldPosition().x > 2.1f, "CCD ignored connected collision suppression");
    }

    void testWritebackCallbackDestroysConnectedBody() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 2}};
        auto first = std::make_unique<Part>();
        auto *bodyA = first.get();
        first->setBodyMode(BodyMode::Dynamic);
        auto attachmentA = std::make_unique<Attachment>();
        auto *a = attachmentA.get();
        first->addChild(std::move(attachmentA));
        world.addChild(std::move(first));
        auto second = std::make_unique<Part>();
        auto *bodyB = second.get();
        second->setBodyMode(BodyMode::Dynamic);
        second->setPosition({2, 0, 0});
        auto attachmentB = std::make_unique<Attachment>();
        auto *b = attachmentB.get();
        b->setPosition({-2, 0, 0});
        second->addChild(std::move(attachmentB));
        world.addChild(std::move(second));
        auto weld = std::make_unique<WeldConstraint>();
        auto *joint = weld.get();
        weld->setAttachments(a, b);
        world.addChild(std::move(weld));
        const auto handleA = simulation.bodyFor(*bodyA).value();
        const auto handleB = simulation.bodyFor(*bodyB).value();
        bool destroyed = false;
        auto connection = bodyA->PositionChanged.connect([&](glm::vec3, glm::vec3) {
            if (!destroyed) {
                destroyed = true;
                bodyB->destroy();
            }
        });
        simulation.setLinearVelocity(handleA, {1, 0, 0});
        simulation.step();
        check(destroyed && !simulation.body(handleB) && !joint->attachmentB(),
              "writeback callback did not safely remove connected body");
        simulation.step();
        connection.disconnect();
    }

    void testAttachmentDestructionBothEndpoints() {
        for (bool destroyFirst : {false, true}) {
            World world;
            Simulation simulation{world, {.gravity = {0, 0, 0}}};
            auto fixed = std::make_unique<Part>();
            auto first = std::make_unique<Attachment>();
            auto *a = first.get();
            fixed->addChild(std::move(first));
            world.addChild(std::move(fixed));
            auto moving = std::make_unique<Part>();
            moving->setBodyMode(BodyMode::Dynamic);
            moving->setPosition({2, 0, 0});
            auto second = std::make_unique<Attachment>();
            auto *b = second.get();
            b->setPosition({-2, 0, 0});
            moving->addChild(std::move(second));
            world.addChild(std::move(moving));
            auto weld = std::make_unique<WeldConstraint>();
            auto *joint = weld.get();
            weld->setAttachments(a, b);
            world.addChild(std::move(weld));
            simulation.step();
            (destroyFirst ? a : b)->destroy();
            check((destroyFirst ? joint->attachmentA() : joint->attachmentB()) == nullptr,
                  "destroyed endpoint was not cleared");
            simulation.step();
            check(simulation.diagnostics().activeConstraints == 0,
                  "constraint retained a destroyed endpoint");
        }
    }

    void testBodyDestructionBothEndpoints() {
        for (bool destroyFirst : {false, true}) {
            World world;
            Simulation simulation{world, {.gravity = {0, 0, 0}}};
            auto fixed = std::make_unique<Part>();
            auto *fixedBody = fixed.get();
            auto first = std::make_unique<Attachment>();
            auto *a = first.get();
            fixed->addChild(std::move(first));
            world.addChild(std::move(fixed));
            auto moving = std::make_unique<Part>();
            auto *movingBody = moving.get();
            moving->setBodyMode(BodyMode::Dynamic);
            moving->setPosition({2, 0, 0});
            auto second = std::make_unique<Attachment>();
            auto *b = second.get();
            b->setPosition({-2, 0, 0});
            moving->addChild(std::move(second));
            world.addChild(std::move(moving));
            auto weld = std::make_unique<WeldConstraint>();
            auto *joint = weld.get();
            weld->setAttachments(a, b);
            world.addChild(std::move(weld));
            simulation.step();
            (destroyFirst ? fixedBody : movingBody)->destroy();
            check((destroyFirst ? joint->attachmentA() : joint->attachmentB()) == nullptr,
                  "destroyed body's attachment was not cleared");
            simulation.step();
            check(simulation.diagnostics().activeConstraints == 0,
                  "destroyed body remained in constraint solver");
        }
    }

    void testConstraintRemovalWakesBody() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 2}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({2, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({-2, 0, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto weld = std::make_unique<WeldConstraint>();
        auto *joint = weld.get();
        weld->setAttachments(a, b);
        world.addChild(std::move(weld));
        const auto handle = simulation.bodyFor(*body).value();
        for (int index = 0; index < 60; ++index) simulation.step();
        check(simulation.body(handle)->sleeping, "constrained body did not sleep");
        joint->destroy();
        check(!simulation.body(handle)->sleeping, "removing constraint did not wake body");
        simulation.step();
        check(simulation.diagnostics().activeConstraints == 0, "removed constraint remained active");
    }

    void testContactCallbackDestroysEndpoint() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 2}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({2, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({-2, 0, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto obstacle = std::make_unique<Part>();
        obstacle->setPosition({2.8f, 0, 0});
        world.addChild(std::move(obstacle));
        auto weld = std::make_unique<WeldConstraint>();
        auto *joint = weld.get();
        weld->setAttachments(a, b);
        world.addChild(std::move(weld));
        const auto handle = simulation.bodyFor(*body).value();
        bool destroyed = false;
        auto connection = simulation.ContactBegin.connect([&](ContactEvent event) {
            if (!destroyed && (event.a == handle || event.b == handle)) {
                destroyed = true;
                body->destroy();
            }
        });
        simulation.step();
        check(destroyed && simulation.body(handle) == nullptr && joint->attachmentB() == nullptr,
              "contact callback did not safely remove connected body");
        simulation.step();
        connection.disconnect();
    }

    void testBreakReconfigurationDuringWriteback() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 1}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({2, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({-2, 0, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto weld = std::make_unique<WeldConstraint>();
        auto *joint = weld.get();
        weld->setAttachments(a, b);
        weld->setBreakThresholds(0.0f, 0.0f);
        world.addChild(std::move(weld));
        int breaks = 0;
        auto onBreak = joint->Broken.connect([&] { ++breaks; });
        auto onMove = body->PositionChanged.connect([&](glm::vec3, glm::vec3) {
            joint->setBreakThresholds(std::numeric_limits<float>::infinity(),
                                      std::numeric_limits<float>::infinity());
        });
        simulation.setLinearVelocity(simulation.bodyFor(*body).value(), {3, 0, 0});
        simulation.step();
        check(joint->enabled() && breaks == 0, "stale break disabled a reconfigured joint");
        onMove.disconnect();
        onBreak.disconnect();
    }

    bool breaksOnImpact(unsigned substeps, float threshold) {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f,
                                      .substeps = substeps}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setMass(1.0f);
        moving->setPosition({2, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({-2, 0, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto weld = std::make_unique<WeldConstraint>();
        auto *joint = weld.get();
        weld->setAttachments(a, b);
        weld->setBreakThresholds(threshold, std::numeric_limits<float>::infinity());
        world.addChild(std::move(weld));
        simulation.setLinearVelocity(simulation.bodyFor(*body).value(), {1, 0, 0});
        simulation.step();
        return !joint->enabled();
    }

    void testBreakThresholdAcrossSubsteps() {
        check(breaksOnImpact(1, 20.0f) && breaksOnImpact(8, 20.0f),
              "impact did not exceed the low break threshold across substeps");
        check(!breaksOnImpact(1, 150.0f) && !breaksOnImpact(8, 150.0f),
              "impact spuriously exceeded the high break threshold across substeps");
    }

    void testBreakAttachmentReparentDuringWriteback() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 1}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({2, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({-2, 0, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto replacement = std::make_unique<Part>();
        auto *replacementBody = replacement.get();
        replacement->setPosition({5, 0, 0});
        world.addChild(std::move(replacement));
        auto weld = std::make_unique<WeldConstraint>();
        auto *joint = weld.get();
        weld->setAttachments(a, b);
        weld->setBreakThresholds(0.0f, 0.0f);
        world.addChild(std::move(weld));
        int breaks = 0;
        auto onBreak = joint->Broken.connect([&] { ++breaks; });
        auto onMove = body->PositionChanged.connect([&](glm::vec3, glm::vec3) {
            replacementBody->reparentChild(*b);
        });
        simulation.setLinearVelocity(simulation.bodyFor(*body).value(), {3, 0, 0});
        simulation.step();
        check(joint->enabled() && breaks == 0 && b->physicalOwner() == replacementBody,
              "stale break disabled a reparented joint");
        onMove.disconnect();
        onBreak.disconnect();
    }

    void testBreakAttachmentFrameEditDuringWriteback() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 1}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({2, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({-2, 0, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto weld = std::make_unique<WeldConstraint>();
        auto *joint = weld.get();
        weld->setAttachments(a, b);
        weld->setBreakThresholds(0.0f, 0.0f);
        world.addChild(std::move(weld));
        int breaks = 0;
        auto onBreak = joint->Broken.connect([&] { ++breaks; });
        auto onMove = body->PositionChanged.connect([&](glm::vec3, glm::vec3) {
            b->setPosition({-1.5f, 0, 0});
        });
        simulation.setLinearVelocity(simulation.bodyFor(*body).value(), {3, 0, 0});
        simulation.step();
        check(joint->enabled() && breaks == 0, "stale break disabled a reframed joint");
        onMove.disconnect();
        onBreak.disconnect();
    }

    void testBreakReenabledDuringDisableEvent() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 1}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({2, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({-2, 0, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto weld = std::make_unique<WeldConstraint>();
        auto *joint = weld.get();
        weld->setAttachments(a, b);
        weld->setBreakThresholds(0.0f, 0.0f);
        world.addChild(std::move(weld));
        bool changed = false;
        auto onChange = joint->ConstraintChanged.connect([&] {
            if (!joint->enabled() && !changed) {
                changed = true;
                joint->setBreakThresholds(std::numeric_limits<float>::infinity(),
                                          std::numeric_limits<float>::infinity());
                joint->setEnabled(true);
            }
        });
        int breaks = 0;
        auto onBreak = joint->Broken.connect([&] { ++breaks; });
        simulation.setLinearVelocity(simulation.bodyFor(*body).value(), {3, 0, 0});
        simulation.step();
        check(changed && breaks == 1 && joint->enabled(), "break callback re-enable was lost");
        simulation.step();
        check(breaks == 1, "re-enabled constraint broke on an old snapshot");
        onChange.disconnect();
        onBreak.disconnect();
    }

    void testBreakTorque() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 2}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({2, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({-2, 0, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto weld = std::make_unique<WeldConstraint>();
        auto *joint = weld.get();
        weld->setAttachments(a, b);
        weld->setBreakThresholds(std::numeric_limits<float>::infinity(), 0.01f);
        int breaks = 0;
        auto connection = weld->Broken.connect([&] { ++breaks; });
        world.addChild(std::move(weld));
        simulation.setAngularVelocity(simulation.bodyFor(*body).value(), {1, 0, 0});
        simulation.step();
        check(breaks == 1 && !joint->enabled(), "torque threshold did not break weld");
        simulation.step();
        check(breaks == 1, "torque break fired more than once");
        connection.disconnect();
    }

    void testPrismaticMotorForceCap() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 4}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({0, 3, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({0, -3, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto slider = std::make_unique<PrismaticConstraint>();
        auto *joint = slider.get();
        slider->setAttachments(a, b);
        slider->setMotor(true, 10.0f, 0.0f);
        world.addChild(std::move(slider));
        for (int i = 0; i < 30; ++i) simulation.step();
        check(std::abs(body->worldPosition().x) < 0.001f, "zero-force slider motor moved body");
        joint->setMotor(true, 10.0f, 0.05f);
        simulation.step();
        check(simulation.diagnostics().maxConstraintForce <= 0.051f, "slider motor exceeded force cap");
    }

    void testHingeMotorTorqueCap() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 4}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({3, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({-3, 0, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto hinge = std::make_unique<HingeConstraint>();
        auto *joint = hinge.get();
        hinge->setAttachments(a, b);
        hinge->setMotor(true, 10.0f, 0.0f);
        world.addChild(std::move(hinge));
        for (int i = 0; i < 30; ++i) simulation.step();
        check(std::abs(body->worldPFrame().rotation.x) < 0.001f, "zero-torque hinge motor moved body");
        joint->setMotor(true, 10.0f, 0.01f);
        simulation.step();
        check(simulation.diagnostics().maxConstraintTorque <= 0.011f, "hinge motor exceeded torque cap");
    }

    void testRepeatedCreationAndDestruction() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        for (int iteration = 0; iteration < 30; ++iteration) {
            auto moving = std::make_unique<Part>();
            auto *body = moving.get();
            moving->setBodyMode(BodyMode::Dynamic);
            moving->setPosition({2, 0, 0});
            auto second = std::make_unique<Attachment>();
            auto *b = second.get();
            b->setPosition({-2, 0, 0});
            moving->addChild(std::move(second));
            world.addChild(std::move(moving));
            auto weld = std::make_unique<WeldConstraint>();
            auto *joint = weld.get();
            weld->setAttachments(a, b);
            world.addChild(std::move(weld));
            simulation.step();
            check(simulation.diagnostics().activeConstraints == 1, "created constraint not tracked");
            body->destroy();
            simulation.step();
            check(simulation.diagnostics().activeConstraints == 0 && joint->attachmentB() == nullptr,
                  "destroyed body retained an active endpoint");
            joint->destroy();
        }
        check(simulation.bodyCount() == 1, "repeated destruction retained bodies");
    }

    void testExternalFrameEditDuringWriteback() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 1}};
        auto first = std::make_unique<Part>();
        auto *bodyA = first.get();
        first->setBodyMode(BodyMode::Dynamic);
        world.addChild(std::move(first));
        auto second = std::make_unique<Part>();
        auto *bodyB = second.get();
        second->setBodyMode(BodyMode::Dynamic);
        second->setPosition({2, 0, 0});
        world.addChild(std::move(second));
        const auto handleA = simulation.bodyFor(*bodyA).value();
        const auto handleB = simulation.bodyFor(*bodyB).value();
        bool edited = false;
        auto connection = bodyA->PositionChanged.connect([&](glm::vec3, glm::vec3) {
            if (!edited) {
                edited = true;
                bodyB->setPosition({10, 0, 0});
            }
        });
        simulation.setLinearVelocity(handleA, {1, 0, 0});
        simulation.step();
        check(edited && std::abs(bodyB->worldPosition().x - 10.0f) < 0.001f &&
              std::abs(simulation.body(handleB)->worldPose.position.x - 10.0f) < 0.001f,
              "writeback overwrote an external body transform edit");
        connection.disconnect();
    }

    void testReentrantAdvanceRejected() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 1}};
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        world.addChild(std::move(moving));
        bool rejected = false;
        auto connection = body->PositionChanged.connect([&](glm::vec3, glm::vec3) {
            try { simulation.advance(0.0f); }
            catch (const std::logic_error &) { rejected = true; }
        });
        simulation.setLinearVelocity(simulation.bodyFor(*body).value(), {1, 0, 0});
        simulation.step();
        check(rejected, "recursive simulation advance was not rejected");
        connection.disconnect();
    }

    void testReentrantStepRejected() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 1}};
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        world.addChild(std::move(moving));
        bool rejected = false;
        auto connection = body->PositionChanged.connect([&](glm::vec3, glm::vec3) {
            try { simulation.step(); }
            catch (const std::logic_error &) { rejected = true; }
        });
        simulation.setLinearVelocity(simulation.bodyFor(*body).value(), {1, 0, 0});
        simulation.step();
        check(rejected, "recursive simulation step was not rejected");
        connection.disconnect();
        simulation.step();
    }

    void testReconfigureWakesBody() {
        World world;
        Simulation simulation{world, {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 2}};
        auto fixed = std::make_unique<Part>();
        auto first = std::make_unique<Attachment>();
        auto *a = first.get();
        fixed->addChild(std::move(first));
        world.addChild(std::move(fixed));
        auto moving = std::make_unique<Part>();
        auto *body = moving.get();
        moving->setBodyMode(BodyMode::Dynamic);
        moving->setPosition({2, 0, 0});
        auto second = std::make_unique<Attachment>();
        auto *b = second.get();
        b->setPosition({-2, 0, 0});
        moving->addChild(std::move(second));
        world.addChild(std::move(moving));
        auto hinge = std::make_unique<HingeConstraint>();
        auto *joint = hinge.get();
        hinge->setAttachments(a, b);
        world.addChild(std::move(hinge));
        const auto handle = simulation.bodyFor(*body).value();
        for (int index = 0; index < 60; ++index) simulation.step();
        check(simulation.body(handle)->sleeping, "hinged body did not sleep");
        joint->setMotor(true, 1.0f, 10.0f);
        check(!simulation.body(handle)->sleeping, "reconfiguring joint did not wake body");
        simulation.step();
        check(simulation.body(handle)->angularVelocity.x > 0.01f, "reconfigured motor did not drive body");
    }

    void testValidation() {
        HingeConstraint hinge;
        PrismaticConstraint slider;
        BallSocketConstraint socket;
        MotorConstraint motor;
        bool rejected = false;
        try { hinge.setLimits(true, 1.0f, -1.0f); } catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "hinge accepted inverted limits");
        rejected = false;
        try { slider.setMotor(true, std::numeric_limits<float>::quiet_NaN(), 1.0f); }
        catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "slider accepted non-finite speed");
        rejected = false;
        try { socket.setLimits(true, -1.0f, -0.2f, 0.2f); } catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "socket accepted negative swing");
        rejected = false;
        try { motor.setResponse(-1.0f, 1.0f); } catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "motor accepted negative stiffness");
        rejected = false;
        try { motor.setTarget({.rotation = glm::quat{0, 0, 0, 0}}); }
        catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "motor accepted a zero quaternion");
        rejected = false;
        try { motor.setTarget({.rotation = glm::quat{1e30f, 0, 0, 0}}); }
        catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "motor accepted a quaternion with overflowing length");
        rejected = false;
        try { motor.setTarget({.position = {std::numeric_limits<float>::infinity(), 0, 0}}); }
        catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "motor accepted an infinite target");
        rejected = false;
        try { hinge.setMotor(true, 1.0f, std::numeric_limits<float>::quiet_NaN()); }
        catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "hinge accepted a NaN torque cap");
        rejected = false;
        try { slider.setLimits(true, -1.0f, std::numeric_limits<float>::infinity()); }
        catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "slider accepted an infinite travel limit");
        Attachment attachment;
        rejected = false;
        try { attachment.setRotation(glm::quat{0, 0, 0, 0}); }
        catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "attachment accepted a zero rotation");
        rejected = false;
        try { attachment.setPosition({std::numeric_limits<float>::quiet_NaN(), 0, 0}); }
        catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "attachment accepted a non-finite position");
        rejected = false;
        try { hinge.setBreakThresholds(-1.0f, 1.0f); }
        catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "constraint accepted a negative break threshold");
        SpringConstraint spring;
        rejected = false;
        try { spring.setSpring(1.0f, std::numeric_limits<float>::infinity(), 1.0f, 1.0f); }
        catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "spring accepted infinite stiffness");
        rejected = false;
        try { socket.setLimits(true, 0.5f, 0.3f, -0.3f); }
        catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "socket accepted inverted twist limits");
        rejected = false;
        try { attachment.setRotation(glm::quat{1e30f, 0, 0, 0}); }
        catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "attachment accepted a quaternion with overflowing length");
        rejected = false;
        try { hinge.setMotor(true, std::numeric_limits<float>::infinity(), 1.0f); }
        catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "hinge accepted infinite motor speed");
        rejected = false;
        try { spring.setSpring(-1.0f, 1.0f, 1.0f, 1.0f); }
        catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "spring accepted negative rest length");
        rejected = false;
        try { motor.setLimits(-1.0f, 1.0f); }
        catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "motor accepted negative force limit");
    }

    void testReparentAndCrossWorld() {
        World world;
        World other;
        Simulation simulation{world, {.gravity = {0, 0, 0}}};
        auto first = std::make_unique<Part>();
        auto *one = first.get();
        auto aOwner = std::make_unique<Attachment>();
        auto *a = aOwner.get();
        first->addChild(std::move(aOwner));
        world.addChild(std::move(first));
        auto second = std::make_unique<Part>();
        auto *two = second.get();
        second->setBodyMode(BodyMode::Dynamic);
        second->setPosition({3, 0, 0});
        auto bOwner = std::make_unique<Attachment>();
        auto *b = bOwner.get();
        b->setPosition({-3, 0, 0});
        second->addChild(std::move(bOwner));
        world.addChild(std::move(second));
        auto weld = std::make_unique<WeldConstraint>();
        auto *joint = weld.get();
        weld->setAttachments(a, b);
        world.addChild(std::move(weld));
        simulation.step();
        check(simulation.diagnostics().activeConstraints == 1, "valid endpoints were not active");
        one->reparentChild(*b);
        simulation.step();
        check(simulation.diagnostics().activeConstraints == 0, "same-body endpoints were active");
        two->reparentChild(*b);
        simulation.step();
        check(simulation.diagnostics().activeConstraints == 1, "reparented endpoint did not reactivate");
        other.reparentChild(*two);
        simulation.step();
        check(simulation.diagnostics().activeConstraints == 0, "cross-world endpoint was active");
        check(joint->attachmentB() == b, "cross-world endpoint was unexpectedly destroyed");
    }
}

int main() {
    try {
        testWeldAndEndpointLifecycle();
        testWeldGravityAndImpulse();
        testBreakEvent();
        testBreakEvent(0.8f);
        testCollisionFiltering();
        testPrismaticLimitsAndMotor();
        testHingeLimitsAndMotor();
        testSpringAndMotor();
        testSpringOffCenterAndCompression();
        testBallSocketLimits();
        testBallSocketTwistLimit();
        testPrismaticLocksRotation();
        testHingeLockedAxes();
        testFreeBallSocketRotation();
        testMotorUnderContact();
        testMotorForceAndTorqueCaps();
        testMotorDampingOnLightBody();
        testWakeAndCallbackDestruction();
        testChainParity();
        testFreeChainIslandParity();
        testJointChainWithContactAndMassRatios();
        testTranslatedHighMassRatioChain();
        testSpringDampingAndSubsteps();
        testNestedRotatedFrames();
        testTeleportInvalidatesSolverState();
        testMovingKinematicAnchor();
        testConnectedSphereCcdFiltering();
        testWritebackCallbackDestroysConnectedBody();
        testAttachmentDestructionBothEndpoints();
        testBodyDestructionBothEndpoints();
        testConstraintRemovalWakesBody();
        testContactCallbackDestroysEndpoint();
        testBreakReconfigurationDuringWriteback();
        testBreakAttachmentReparentDuringWriteback();
        testBreakAttachmentFrameEditDuringWriteback();
        testBreakReenabledDuringDisableEvent();
        testBreakTorque();
        testBreakThresholdAcrossSubsteps();
        testPrismaticMotorForceCap();
        testHingeMotorTorqueCap();
        testRepeatedCreationAndDestruction();
        testExternalFrameEditDuringWriteback();
        testReentrantStepRejected();
        testReentrantAdvanceRejected();
        testReconfigureWakesBody();
        testValidation();
        testReparentAndCrossWorld();
    } catch (const std::exception &error) {
        std::cerr << "ConstraintTest: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
