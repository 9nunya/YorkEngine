#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

#include "engine/core/world/world.hxx"
#include "engine/filesystem/file_system_service.hxx"
#include "engine/input/input_service.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/physics/instances/constraints/ball_socket_constraint.hxx"
#include "engine/physics/instances/constraints/hinge_constraint.hxx"
#include "engine/physics/instances/constraints/motor_constraint.hxx"
#include "engine/physics/instances/constraints/prismatic_constraint.hxx"
#include "engine/physics/instances/constraints/spring_constraint.hxx"
#include "engine/physics/instances/constraints/weld_constraint.hxx"
#include "engine/render/part_instance.hxx"
#include "engine/scripting/luau_runtime.hxx"

namespace {
    void check(bool value, const char *message) {
        if (!value) throw std::runtime_error(message);
    }

    struct FakeInputDevice final : york::input::InputDevice {
        std::unordered_set<york::input::KeyCode> held;
        std::unordered_set<york::input::KeyCode> pressed;
        std::array<float, york::input::GamepadInput::axisCount> axes{};

        [[nodiscard]] bool isKeyDown(const york::input::KeyCode key) const override
            { return held.contains(key); }
        [[nodiscard]] bool wasKeyPressed(const york::input::KeyCode key) const override
            { return pressed.contains(key); }
        [[nodiscard]] float gamepadAxis(const york::input::GamepadAxis axis) const override
            { return axes[static_cast<int>(axis)]; }

        [[nodiscard]] glm::vec2 consumeMouseDelta() override { return {}; }
        [[nodiscard]] glm::vec2 consumeScrollDelta() override { return {}; }
        [[nodiscard]] glm::vec2 mousePosition() const override { return {}; }
        // Capture and MouseBehavior share one state, like the real device.
        york::input::MouseBehavior behavior{york::input::MouseBehavior::Default};
        [[nodiscard]] bool isMouseCaptured() const override
            { return behavior == york::input::MouseBehavior::LockCenter; }
        void setMouseCaptured(const bool captured) override
            { behavior = captured ? york::input::MouseBehavior::LockCenter
                                  : york::input::MouseBehavior::Default; }
        [[nodiscard]] york::input::MouseBehavior mouseBehavior() const override { return behavior; }
        void setMouseBehavior(const york::input::MouseBehavior value) override { behavior = value; }
    };
}

int main() {
    try {
        york::engine::LuauRuntime runtime{std::chrono::milliseconds{20}};
        check(runtime.memoryBytes() > 0, "VM memory accounting is empty");
        check(runtime.execute("local x: number = 2; assert(x + 3 == 5); sharedValue = 42", "first.luau").empty(),
              "valid Luau did not execute");
        check(runtime.execute("assert(sharedValue == nil); assert(io == nil and package == nil and dofile == nil)",
                              "sandbox.luau").empty(), "script sandbox leaked globals or host access");
        const std::string syntax = runtime.execute("local =", "syntax.luau");
        check(syntax.find("syntax.luau") != std::string::npos, "syntax error omitted source name");
        const std::string failure = runtime.execute("error('intentional failure')", "runtime.luau");
        check(failure.find("runtime.luau") != std::string::npos &&
              failure.find("intentional failure") != std::string::npos, "runtime error omitted source or message");
        const std::string trace = runtime.execute(
            "local function inner() error('stack failure') end\nlocal function outer() inner() end\nouter()",
            "trace.luau");
        check(trace.find("stack backtrace:") != std::string::npos &&
              trace.find("trace.luau:1") != std::string::npos && trace.find("trace.luau:2") != std::string::npos,
              "runtime error omitted nested source stack");
        const std::string timeout = runtime.execute("while true do end", "loop.luau");
        check(timeout.find("budget") != std::string::npos, "runaway script was not interrupted");
        check(runtime.execute("assert(1 + 1 == 2)", "recovery.luau").empty(), "VM did not recover after timeout");

        york::engine::World world;
        york::engine::physics::Simulation simulation{world, {.gravity = {0, 0, 0}}};
        york::engine::LuauRuntime bridge{world, simulation};
        const std::string result = bridge.execute(R"(
            local orphan = Instance.new("Part")
            assert(not pcall(function() orphan.Parent = orphan end))
            orphan.Name = "StillAlive"
            assert(orphan.Name == "StillAlive")
            orphan:Destroy()
            local part = Instance.new("Part")
            part.Name = "Floor"
            part.Size = Vector3.new(20, 1, 20)
            local color = Color3.new(0.25, 0.5, 1)
            assert(color.R == 0.25 and color.G == 0.5 and color.B == 1)
            assert(not pcall(function() color.R = 0 end))
            assert(not pcall(function() Color3.new(-1, 0, 0) end))
            local rotation = Quaternion.new(2, 0, 0, 0)
            assert(rotation.W == 1 and rotation.X == 0)
            assert(not pcall(function() Quaternion.new(0, 0, 0, 0) end))
            local function near(a, b) assert(math.abs(a - b) < 1e-5, a .. " is not " .. b) end
            local function nearQ(q, w, x, y, z) near(q.W, w) near(q.X, x) near(q.Y, y) near(q.Z, z) end
            local function nearV(v, x, y, z) near(v.x, x) near(v.y, y) near(v.z, z) end
            local function one() return math.random() * 2 - 1 end
            for _ = 1, 200 do
                local q, r = Quaternion.new(one(), one(), one(), 1), Quaternion.new(one(), 1, one(), one())
                local v = Vector3.new(one(), one(), one())
                nearQ(Quaternion.conjugate(q), q.W, -q.X, -q.Y, -q.Z)
                nearQ(Quaternion.normalize(q), q.W, q.X, q.Y, q.Z)
                near(Quaternion.dot(q, r), q.W * r.W + q.X * r.X + q.Y * r.Y + q.Z * r.Z)
                local axis = Vector3.new(q.X, q.Y, q.Z)
                local turned = v + vector.cross(axis, vector.cross(axis, v) + v * q.W) * 2
                nearV(Quaternion.rotate(q, v), turned.x, turned.y, turned.z)
                local angle = one() * 3
                local about = vector.normalize(Vector3.new(one(), one(), 1.5))
                local back = Quaternion.log(Quaternion.fromAxisAngle(about, angle))
                nearV(back, about.x * angle, about.y * angle, about.z * angle)
            end
            nearV(Quaternion.log(Quaternion.new(1, 0, 0, 0)), 0, 0, 0)
            assert(not pcall(function() return Quaternion.new(1, 0, 0, 0).XY end))
            assert(not pcall(function() rotation.W = 0 end))
            part.PFrame = PFrame.new(Vector3.new(0, -0.5, 0), rotation)
            assert(part.PFrame.Position == Vector3.new(0, -0.5, 0))
            assert(part.PFrame.Rotation.W == 1)
            assert(not pcall(function() part.PFrame = {} end))
            part.Parent = game.World
            assert(part.WorldPFrame.Position == Vector3.new(0, -0.5, 0))
            assert(part.Parent == game.World)
            assert(#game.World:GetChildren() == 1)
            local child = Instance.new("Attachment")
            child.Parent = part
            assert(not pcall(function() part.Parent = child end))
            assert(part.Parent == game.World)
            assert(child.Parent == part)
            child.Parent = nil
            child.Parent = part
            child:Destroy()
            assert(not pcall(function() return child.Name end))
        )", "instance_test.luau");
        if (!result.empty()) throw std::runtime_error(result);
        const auto children = world.children();
        check(children.size() == 1 && children.front()->name() == "Floor", "script did not create a World Part");
        const auto *part = dynamic_cast<york::engine::Part *>(children.front());
        check(part && part->size().x == 20.0f && part->worldPosition().y == -0.5f,
              "script Part properties did not reach native World");
        const std::string worldGuard = bridge.execute("assert(not pcall(function() game.World:Destroy() end))", "world_guard.luau");
        check(worldGuard.empty(), "script was able to destroy the World");

        // Native event listeners can destroy an object while a script holds it.
        auto victim = std::make_unique<york::engine::Part>();
        victim->setName("Victim");
        auto *victimPtr = victim.get();
        world.addChild(std::move(victim));
        auto trigger = std::make_unique<york::engine::Part>();
        trigger->setName("Trigger");
        auto connection = trigger->NameChanged.connect([victimPtr](std::string, std::string) {
            victimPtr->destroy();
        });
        world.addChild(std::move(trigger));
        const std::string nativeDestroy = bridge.execute(R"(
            local victim, trigger
            for _, child in game.World:GetChildren() do
                if child.Name == "Victim" then victim = child end
                if child.Name == "Trigger" then trigger = child end
            end
            assert(victim and trigger)
            trigger.Name = "Triggered"
            assert(not pcall(function() return victim.Name end))
            assert(not pcall(function() victim.Parent = game.World end))
        )", "native_destroy.luau");
        connection.disconnect();
        if (!nativeDestroy.empty()) throw std::runtime_error(nativeDestroy);

        const std::string jointResult = bridge.execute(R"(
            local a = Instance.new("Part")
            a.Position = Vector3.new(30, 0, 0)
            a.Parent = game.World
            local b = Instance.new("Part")
            b.BodyMode = "Dynamic"
            assert(b.BodyMode == "Dynamic")
            b:SetMass(2)
            b:SetDamping(0.1, 0.2)
            b:SetContinuousCollision(false)
            assert(not pcall(function() b:SetMass(-1) end))
            assert(not pcall(function() b:SetDamping(-1, 0) end))
            b.Position = Vector3.new(32, 0, 0)
            assert(not pcall(function() b:ApplyImpulse(Vector3.new(2, 0, 0)) end))
            b.Parent = game.World
            assert(not pcall(function() b:ApplyImpulse(Vector3.new(0/0, 0, 0)) end))
            b:ApplyImpulse(Vector3.new(2, 0, 0), Vector3.new(32, 1, 0))
            b:ApplyForce(Vector3.new(0, 3, 0), Vector3.new(33, 0, 0))
            local aa = Instance.new("Attachment")
            aa.Parent = a
            local bb = Instance.new("Attachment")
            bb.Position = Vector3.new(-2, 0, 0)
            bb.Parent = b
            local weld = Instance.new("WeldConstraint")
            weld.AttachmentA = aa
            weld.AttachmentB = bb
            assert(weld.AttachmentA == aa and weld.Enabled)
            weld.CollideConnected = true
            assert(weld.CollideConnected)
            weld.Parent = game.World
        )", "joint.luau");
        if (!jointResult.empty()) throw std::runtime_error(jointResult);
        york::engine::Part *dynamic = nullptr;
        for (auto *entry : world.children()) {
            auto *candidate = dynamic_cast<york::engine::Part *>(entry);
            if (candidate && candidate->bodyMode() == york::engine::physics::BodyMode::Dynamic) dynamic = candidate;
        }
        check(dynamic != nullptr, "script-created dynamic Part is missing");
        const auto *body = simulation.body(simulation.bodyFor(*dynamic).value());
        check(body && body->linearVelocity.x > 0.0f && body->angularVelocity.z < 0.0f &&
              body->force.y == 3.0f && body->torque.z == 3.0f && body->massProperties.mass == 2.0f &&
              body->linearDamping == 0.1f && body->angularDamping == 0.2f,
              "script physical settings or point loads did not reach the simulation");
        simulation.step();
        check(simulation.diagnostics().activeConstraints == 1, "script-created joint was not registered");
        for (int i = 0; i < 30; ++i) simulation.step();
        check(std::abs(dynamic->worldPosition().x - 32.0f) < 0.1f,
              "script-created weld did not constrain body motion");
        {
            york::engine::World pileWorld;
            york::engine::physics::Simulation pile{pileWorld, {}};
            york::engine::LuauRuntime pileScripts{pileWorld, pile};
            const std::string made = pileScripts.execute(R"(
                local function part(name, at, size, mode, group)
                    local made = Instance.new("Part")
                    made.Name, made.Position, made.Size, made.CollisionGroup = name, at, size, group
                    made.Parent = game.World
                    made.BodyMode = mode
                end
                part("Floor", Vector3.new(0, -0.5, 0), Vector3.new(20, 1, 20), "Static", 0)
                for k = 1, 3 do part("Box" .. k, Vector3.new(k * 3, 0.5, 0), Vector3.new(1, 1, 1), "Dynamic", 40 + k) end
            )", "pile.luau");
            if (!made.empty()) throw std::runtime_error(made);
            for (int i = 0; i < 60; ++i) pile.step();
            const std::string asked = pileScripts.execute(R"(
                local world = game.World
                local floor, box
                for _, contact in world:GetContacts() do
                    for _, part in { contact.A, contact.B } do
                        if part.Name == "Floor" then floor = part elseif part.Name == "Box2" then box = part end
                    end
                end
                assert(#world:GetContacts() == 3, "three boxes on the floor")
                for _, about in { box, 42 } do
                    local own = world:GetContacts(0, about)
                    assert(#own == 1 and (own[1].A == box or own[1].B == box), "only its own contact")
                end
                assert(#world:GetContacts(nil, floor) == 3 and #world:GetContacts(0, 0) == 3 and #world:GetContacts(0, 99) == 0)
                assert(#world:GetContacts(1e6, box) == 0, "the least impulse still counts")
                local far = Instance.new("Part")
                far.CollisionGroup = -1
                assert(far.CollisionGroup == 4294967295 and #world:GetContacts(0, far.CollisionGroup) == 0)
                assert(not pcall(function() world:GetContacts(0, -1) end) and not pcall(function() world:GetContacts(0, "box") end))
            )", "pile.luau");
            if (!asked.empty()) throw std::runtime_error(asked);
        }
        {
            york::engine::World figureWorld;
            york::engine::physics::Simulation figure{figureWorld, {.gravity = {0, 0, 0}}};
            york::engine::LuauRuntime figureScripts{figureWorld, figure};
            const std::string made = figureScripts.execute(R"(
                local IDENTITY, ZERO = Quaternion.new(1, 0, 0, 0), Vector3.new(0, 0, 0)
                local function part(name, at)
                    local made = Instance.new("Part")
                    made.Name, made.Position, made.BodyMode, made.Parent = name, at, "Dynamic", game.World
                    made:SetMass(1)
                    local joint = Instance.new("Attachment")
                    joint.Parent = made
                    return made, joint
                end
                local hips, a = part("Hips", ZERO)
                local chest, b = part("Chest", Vector3.new(0, 3, 0))
                local function motor(name)
                    local made = Instance.new("MotorConstraint")
                    made.Name, made.AttachmentA, made.AttachmentB = name, a, b
                    made:SetLimits(0, 500)
                    made.Parent = game.World
                    return made
                end
                local muscle, zone = motor("Muscle"), motor("Zone")
                local inertia = Vector3.new(0.2, 0.2, 0.2)
                local function rig()
                    return {
                        Bones = { { Part = hips, Mass = 1, Inertia = inertia }, { Part = chest, Mass = 1, Inertia = inertia } },
                        Joints = { { Parent = 1, Child = 2, Muscle = muscle, Zone = zone,
                            ParentFrame = IDENTITY, ChildFrame = IDENTITY, Anchor = Vector3.new(0, 1, 0), Carried = { 2 },
                            Limit = { Lower = -1, Upper = 1, LowerZone = 0.1, UpperZone = 0.1, Swing = 1, SwingZone = 0.1, Strength = 10, Damping = 1 } } },
                    }
                end
                local function refused(change)
                    local wrong = rig()
                    change(wrong)
                    assert(not pcall(function() game.World:AddMuscles(wrong) end), "a wrong rig is refused")
                end
                refused(function(r) r.Bones[1].Mass = 0 end)
                refused(function(r) r.Bones[2].Part = 5 end)
                refused(function(r) r.Joints[1].Child = 3 end)
                refused(function(r) r.Joints[1].Zone = hips end)
                refused(function(r) r.Joints[1].Limit.Swing = nil end)
                refused(function(r) r.Joints[1].Limit.Strength = -1 end)
                refused(function(r) r.Joints[1].Limit.Damping = -1 end)
                refused(function(r) r.Joints[1].Carried = { 0 } end)
                refused(function(r) r.Joints = nil end)
                local muscles = game.World:AddMuscles(rig())
                local bent = Quaternion.fromAxisAngle(Vector3.new(1, 0, 0), 0.4)
                assert(not pcall(function() muscles:Drive({ Stiffness = {} }) end), "a joint without a stiffness")
                assert(not pcall(function() muscles:Drive({ Targets = { 1 } }) end), "a target that is no rotation")
                assert(not pcall(function() muscles:GetDamping(2) end) and not pcall(function() muscles:GetDrive(0) end))
                for _, wrong in { { Goals = { false } }, { GoalTicks = 0 }, { GoalTicks = 1.5 }, { SpinRate = -1 },
                    { Spins = { false, 5 } }, { SpinHolds = { false, -1 } } } do
                    assert(not pcall(function() muscles:Drive(wrong) end), "a wrong goal or spin is refused")
                end
                muscles:Drive({ Targets = { IDENTITY }, Stiffness = { 200 }, Damping = { 12 }, Yield = { false }, Torques = { false },
                    Eased = { false }, Loose = { false }, Active = { true } })
                muscles:Drive({ Torques = { ZERO } }) -- the rest stays as it was
                muscles:Drive({ Goals = { bent }, GoalTicks = 4 })
                local reached = false
                local ticks = 0
                game:GetService("RunService").PostSimulation:Connect(function()
                    ticks += 1
                    if ticks == 400 then
                        local turned = Quaternion.mul(Quaternion.conjugate(hips.PFrame.Rotation), chest.PFrame.Rotation)
                        local off = Quaternion.log(Quaternion.mul(turned, Quaternion.conjugate(bent)))
                        local stiffness, damping, _, zoneStiffness = muscles:GetDrive(1)
                        reached = vector.magnitude(off) < 0.02 and stiffness == 200 and damping > 0
                            and muscles:GetDamping(1) > 0 and zoneStiffness == 0
                        if not reached then game.World.Name = "missed by " .. vector.magnitude(off) end
                        -- Let go of, but turned: the spin alone moves it.
                        muscles:Drive({ Active = { false }, Spins = { false, Vector3.new(0, 2, 0) }, SpinHolds = { false, 1 }, SpinRate = 1e5 })
                    elseif ticks == 401 and reached then
                        local spin = chest.AngularVelocity -- its socket takes some of it back
                        game.World.Name = if spin.y > 1 and spin.y < 2.1 then "reached" else "spun at " .. tostring(spin)
                        muscles:Destroy()
                        muscles:Destroy()
                        if pcall(function() muscles:Drive({}) end) then game.World.Name = "driven after Destroy" end
                    end
                end)
            )", "muscles.luau");
            if (!made.empty()) throw std::runtime_error(made);
            for (int i = 0; i < 402; ++i) figure.step();
            if (figureWorld.name() != "reached") throw std::runtime_error("muscles from a script: " + figureWorld.name());
        }
        const std::string methodResult = bridge.execute(R"(
            -- Methods are remembered per class: the right one for each class and name, whatever
            -- was asked before and whatever has been collected since.
            local a, b, model = Instance.new("Part"), Instance.new("Part"), Instance.new("Model")
            a.Name, b.Name, model.Name = "a", "b", "model"
            a.Parent, b.Parent, model.Parent = game.World, model, game.World
            for round = 1, 300 do
                assert(#a:GetChildren() == 0 and #model:GetChildren() == 1 and model:FindFirstChild("b") == b)
                assert(b:IsDescendantOf(model) and not a:IsDescendantOf(model))
                assert(a.Name == "a" and b.Name == "b" and model.Name == "model")
                assert(not pcall(function() return a["No" .. round] end), "an unknown name is still an error")
                assert(not pcall(function() return a["Get" .. "Contacts"] end) and game.World.GetContacts ~= nil)
                local junk = {}
                for k = 1, 50 do junk[k] = "junk" .. round .. "." .. k end
            end
            local gone = Instance.new("Part")
            gone:Destroy()
            assert(not pcall(function() return gone.GetChildren end), "a destroyed Instance has no methods")
            a:Destroy()
            model:Destroy()
        )", "methods.luau");
        if (!methodResult.empty()) throw std::runtime_error(methodResult);
        const std::string batchResult = bridge.execute(R"(
            local a = Instance.new("Part")
            a.Position = Vector3.new(60, 0, 0)
            a.Parent = game.World
            local b = Instance.new("Part")
            b.Position = Vector3.new(62, 1, 0)
            b.Parent = game.World
            local frames = game.World:GetPartFrames({a, b})
            assert(#frames == 2 and frames[1].Position == a.PFrame.Position and frames[2].Position == b.PFrame.Position)
            assert(not pcall(function() game.World:GetPartFrames({a, 3}) end))
            local aa, bb = Instance.new("Attachment"), Instance.new("Attachment")
            aa.Parent, bb.Parent = a, b
            local m1, m2 = Instance.new("MotorConstraint"), Instance.new("MotorConstraint")
            for _, m in {m1, m2} do
                m.AttachmentA = aa
                m.AttachmentB = bb
                m.Parent = game.World
            end
            local target = PFrame.new(Vector3.new(0, 0, 0), Quaternion.new(0, 0, 0, 1))
            game.World:SetMotorDrives({ {m1, 5, 1, target}, {m2, 7, 2} })
            assert(not pcall(function() game.World:SetMotorDrives({ {m1, -1, 1} }) end))
            assert(not pcall(function() game.World:SetMotorDrives({ {a, 1, 1} }) end))
            assert(#game.World:GetPartFrames({}) == 0)
        )", "batch.luau");
        if (!batchResult.empty()) throw std::runtime_error(batchResult);
        // As two separate calls would: a bad target still leaves the response applied, and a
        // motor destroyed by its own response is never touched again.
        york::engine::MotorConstraint *doomed = nullptr;
        for (auto *entry : world.children())
            if (auto *motor = dynamic_cast<york::engine::MotorConstraint *>(entry)) doomed = motor;
        check(doomed != nullptr, "script-created motor is missing");
        doomed->setName("doomed");
        const std::string malformed = bridge.execute(R"(
            local m = game.World:FindFirstChild("doomed")
            assert(not pcall(function() game.World:SetMotorDrives({ {m, 11, 3, "not a frame"} }) end))
        )", "batch_malformed.luau");
        if (!malformed.empty()) throw std::runtime_error(malformed);
        check(doomed->stiffness() == 11.0f && doomed->damping() == 3.0f,
              "a malformed target undid the response before it");
        bool destroyed = false;
        auto destroyOnce = doomed->ConstraintChanged.connect([&] {
            if (destroyed) return;
            destroyed = true;
            doomed->destroy();
        });
        const std::string retired = bridge.execute(R"(
            local m = game.World:FindFirstChild("doomed")
            local target = PFrame.new(Vector3.new(0, 0, 0), Quaternion.new(0, 0, 0, 1))
            local ok, message = pcall(function() game.World:SetMotorDrives({ {m, 12, 3, target} }) end)
            assert(not ok and string.find(message, "destroyed"), tostring(message))
        )", "batch_destroyed.luau");
        destroyOnce.disconnect();
        if (!retired.empty()) throw std::runtime_error(retired);
        check(destroyed, "the response listener never ran");

        const std::string jointSettings = bridge.execute(R"(
            local hinge = Instance.new("HingeConstraint")
            hinge:SetLimits(true, -1, 1)
            hinge:SetMotor(true, 3, 8)
            hinge:SetBreakThresholds(50, 20)
            assert(not pcall(function() hinge:SetLimits(true, 2, 1) end))
            hinge.Parent = game.World
            local slider = Instance.new("PrismaticConstraint")
            slider:SetLimits(true, -2, 3)
            slider:SetMotor(true, 4, 10)
            slider.Parent = game.World
            local ball = Instance.new("BallSocketConstraint")
            ball:SetLimits(true, 1, -0.5, 0.5)
            ball.Parent = game.World
            local spring = Instance.new("SpringConstraint")
            spring:SetSpring(2, 40, 5, 100)
            assert(not pcall(function() spring:SetSpring(-1, 40, 5, 100) end))
            local method = spring.SetSpring
            assert(not pcall(function() method(hinge, 1, 1, 1, 1) end))
            spring.Parent = game.World
            local motor = Instance.new("MotorConstraint")
            motor:SetLimits(30, 40)
            motor:SetResponse(50, 6)
            motor:SetTarget(PFrame.new(Vector3.new(1, 2, 3), Quaternion.new(0, 1, 0, 0)))
            motor.Parent = game.World
        )", "joint_settings.luau");
        if (!jointSettings.empty()) throw std::runtime_error(jointSettings);
        bool hingeOk = false, sliderOk = false, ballOk = false, springOk = false, motorOk = false;
        for (auto *entry : world.children()) {
            if (auto *hinge = dynamic_cast<york::engine::HingeConstraint *>(entry))
                hingeOk = hinge->limitsEnabled() && hinge->lowerLimit() == -1 && hinge->upperLimit() == 1 &&
                          hinge->motorEnabled() && hinge->motorSpeed() == 3 && hinge->maxTorque() == 8 &&
                          hinge->breakForce() == 50 && hinge->breakTorque() == 20;
            if (auto *slider = dynamic_cast<york::engine::PrismaticConstraint *>(entry))
                sliderOk = slider->limitsEnabled() && slider->lowerLimit() == -2 && slider->upperLimit() == 3 &&
                           slider->motorEnabled() && slider->motorSpeed() == 4 && slider->maxForce() == 10;
            if (auto *ball = dynamic_cast<york::engine::BallSocketConstraint *>(entry))
                ballOk = ball->limitsEnabled() && ball->maxSwing() == 1 && ball->lowerTwist() == -0.5f;
            if (auto *spring = dynamic_cast<york::engine::SpringConstraint *>(entry))
                springOk = spring->restLength() == 2 && spring->stiffness() == 40 && spring->damping() == 5 && spring->maxForce() == 100;
            if (auto *motor = dynamic_cast<york::engine::MotorConstraint *>(entry))
                motorOk = motor->maxForce() == 30 && motor->maxTorque() == 40 && motor->stiffness() == 50 &&
                          motor->damping() == 6 && motor->target().position == glm::vec3{1, 2, 3} &&
                          motor->target().rotation.x == 1;
        }
        check(hingeOk && sliderOk && ballOk && springOk && motorOk,
              "script constraint settings did not reach native Instances");

        {
            york::engine::World eventWorld;
            auto native = std::make_unique<york::engine::WeldConstraint>();
            auto *weld = native.get();
            eventWorld.addChild(std::move(native));
            auto trigger = std::make_unique<york::engine::Part>();
            trigger->setName("Trigger");
            auto nativeCallback = trigger->NameChanged.connect([weld](std::string, std::string) { weld->Broken.fire(); });
            eventWorld.addChild(std::move(trigger));
            york::engine::LuauRuntime eventRuntime{eventWorld};
            const auto diagnostic = eventRuntime.execute(R"(
                local weld, trigger
                for _, child in game.World:GetChildren() do
                    if child.Name == "WeldConstraint" then weld = child end
                    if child.Name == "Trigger" then trigger = child end
                end
                local calls = 0
                local connection = weld.Broken:Connect(function() calls += 1 end)
                trigger.Name = "First"
                trigger.Name = "Second"
                assert(calls == 2 and connection.Connected)
            )", "nested_event.luau");
            nativeCallback.disconnect();
            if (!diagnostic.empty()) throw std::runtime_error(diagnostic);
            check(eventRuntime.takeDiagnostics().empty(), "nested native events were not delivered");
        }

        {
            york::engine::World eventWorld;
            york::engine::physics::Simulation eventSimulation{eventWorld,
                {.gravity = {0, 0, 0}, .fixedTimeStep = 1.0f / 60.0f, .substeps = 4}};
            york::engine::LuauRuntime eventRuntime{eventWorld, eventSimulation};
            const std::string setup = eventRuntime.execute(R"(
                local fixed = Instance.new("Part")
                fixed.Parent = game.World
                local moving = Instance.new("Part")
                moving.BodyMode = "Dynamic"
                moving.Position = Vector3.new(2, 0, 0)
                moving.Parent = game.World
                local a = Instance.new("Attachment")
                a.Parent = fixed
                local b = Instance.new("Attachment")
                b.Position = Vector3.new(-2, 0, 0)
                b.Parent = moving
                local weld = Instance.new("WeldConstraint")
                weld.AttachmentA = a
                weld.AttachmentB = b
                weld:SetBreakThresholds(0.1, 100000)
                weld.Parent = game.World
                local signal = weld.Broken
                local seen = false
                local connection = signal:Connect(function()
                    assert(not weld.Enabled)
                    seen = true
                end)
                signal:Connect(function() weld:Destroy() end)
                game:GetService("RunService").PostSimulation:Connect(function()
                    assert(seen and not connection.Connected)
                    assert(not pcall(function() signal:Connect(function() end) end))
                    local marker = Instance.new("Instance")
                    marker.Name = "broken"
                    marker.Parent = game.World
                end)
                moving:ApplyImpulse(Vector3.new(4, 0, 0))
            )", "broken_signal.luau");
            if (!setup.empty()) throw std::runtime_error(setup);
            eventSimulation.step();
            const auto diagnostics = eventRuntime.takeDiagnostics();
            if (!diagnostics.empty()) throw std::runtime_error(diagnostics.front());
            bool found = false;
            for (auto *instance : eventWorld.children()) found |= instance->name() == "broken";
            check(found && eventSimulation.diagnostics().brokenConstraints == 1,
                  "script Broken signal did not fire or survive destruction safely");
        }

        {
            york::engine::World runWorld;
            york::engine::physics::Simulation runSimulation{runWorld, {.gravity = {0, 0, 0}}};
            york::engine::LuauRuntime runRuntime{runWorld, runSimulation, std::chrono::milliseconds{20}};
            const std::string setup = runRuntime.execute(R"(
                local service = game:GetService("RunService")
                assert(service == game:GetService("RunService"))
                assert(not pcall(function() game:GetService("Missing") end))
                local body = Instance.new("Part")
                body.Name = "initial"
                body.BodyMode = "Dynamic"
                body.Parent = game.World
                local originalPosition = body.Position
                local pre
                pre = service.PreSimulation:Connect(function(dt)
                    assert(dt > 0 and body.Name == "initial")
                    body.Name = "pre"
                    body:ApplyImpulse(Vector3.new(3, 0, 0))
                    pre:Disconnect()
                    assert(not pre.Connected)
                end)
                service.PostSimulation:Connect(function(dt)
                    assert(dt > 0 and body.Name == "pre")
                    assert(body.Position ~= originalPosition)
                    body.Name = "post"
                end)
                service.Heartbeat:Connect(function(dt)
                    assert(dt == 0.25 and body.Name == "post")
                    body.Name = "heartbeat"
                end)
            )", "run_order.luau");
            if (!setup.empty()) throw std::runtime_error(setup);
            runSimulation.step();
            check(runWorld.children().front()->name() == "post", "simulation callbacks ran out of order");
            runRuntime.heartbeat(0.25f);
            check(runWorld.children().front()->name() == "heartbeat", "Heartbeat callback did not run");
            check(runRuntime.takeDiagnostics().empty(), "RunService reported an unexpected error");
        }

        {
            york::engine::World runWorld;
            york::engine::physics::Simulation runSimulation{runWorld};
            york::engine::LuauRuntime runRuntime{runWorld, runSimulation};
            const std::string setup = runRuntime.execute(R"(
                local service = game:GetService("RunService")
                local marker = Instance.new("Instance")
                marker.Name = ""
                marker.Parent = game.World
                local second
                local first
                first = service.PreSimulation:Connect(function()
                    marker.Name ..= "A"
                    second:Disconnect()
                    service.PreSimulation:Connect(function() marker.Name ..= "C" end)
                    first:Disconnect()
                end)
                second = service.PreSimulation:Connect(function() marker.Name ..= "B" end)
            )", "callback_mutation.luau");
            if (!setup.empty()) throw std::runtime_error(setup);
            runSimulation.step();
            check(runWorld.children().front()->name() == "A", "callback mutation affected the dispatch snapshot");
            runSimulation.step();
            check(runWorld.children().front()->name() == "AC", "new callback did not run on the next tick");
            check(runRuntime.takeDiagnostics().empty(), "callback mutation produced an error");
        }

        {
            york::engine::World runWorld;
            york::engine::physics::Simulation runSimulation{runWorld};
            york::engine::LuauRuntime runRuntime{runWorld, runSimulation, std::chrono::milliseconds{20}};
            const std::string setup = runRuntime.execute(R"(
                local service = game:GetService("RunService")
                service.PreSimulation:Connect(function() error("callback failure") end)
                service.PreSimulation:Connect(function() while true do end end)
                service.PreSimulation:Connect(function()
                    local marker = Instance.new("Instance")
                    marker.Name = "survived"
                    marker.Parent = game.World
                end)
            )", "callback_errors.luau");
            if (!setup.empty()) throw std::runtime_error(setup);
            runSimulation.step();
            const auto errors = runRuntime.takeDiagnostics();
            check(errors.size() == 2 && errors[0].find("callback_errors.luau") != std::string::npos &&
                  errors[0].find("callback failure") != std::string::npos &&
                  errors[1].find("budget") != std::string::npos,
                  "RunService callback errors or timeout were not reported");
            check(runWorld.children().size() == 1, "failed callback prevented later callbacks");
            runSimulation.step();
            check(runRuntime.takeDiagnostics().empty() && runWorld.children().size() == 2,
                  "failed RunService callbacks were not disconnected");
        }

        {
            // Raycast can skip a whole CollisionGroup (a figure's own body).
            york::engine::World world;
            york::engine::physics::Simulation simulation{world, {.gravity = {0, 0, 0}}};
            york::engine::LuauRuntime runtime{world, simulation};
            const std::string setup = runtime.execute(R"(
                local floor = Instance.new("Part")
                floor.Name = "Floor"
                floor.Size = Vector3.new(10, 1, 10)
                floor.PFrame = PFrame.new(Vector3.new(0, -0.5, 0))
                floor.BodyMode = "Static"
                floor.Parent = game.World
                for i = 1, 2 do
                    local limb = Instance.new("Part")
                    limb.Name = "Limb" .. i
                    limb.Size = Vector3.new(1, 0.2, 1)
                    limb.PFrame = PFrame.new(Vector3.new(0, i * 0.5, 0))
                    limb.BodyMode = "Static"
                    limb.CollisionGroup = 9
                    limb.Parent = game.World
                end
            )", "raycast_group_setup.luau");
            if (!setup.empty()) throw std::runtime_error(setup);
            simulation.step();
            const std::string result = runtime.execute(R"(
                local down = Vector3.new(0, -1, 0)
                local hit = game.World:Raycast(Vector3.new(0, 3, 0), down, 10)
                assert(hit and hit.Instance.Name == "Limb2", "without a filter the top limb is hit")
                local skipped = game.World:Raycast(Vector3.new(0, 3, 0), down, 10, 9)
                assert(skipped and skipped.Instance.Name == "Floor", "group 9 is skipped entirely")
                local other = game.World:Raycast(Vector3.new(0, 3, 0), down, 10, 4)
                assert(other and other.Instance.Name == "Limb2", "another group skips nothing here")
                assert(not pcall(function() game.World:Raycast(Vector3.new(0, 3, 0), down, 10, -1) end))
                assert(not pcall(function() game.World:Raycast(Vector3.new(0, 3, 0), down, 10, 1.5) end))
            )", "raycast_group.luau");
            if (!result.empty()) throw std::runtime_error(result);
        }

        {
            york::engine::World world;
            york::engine::physics::Simulation simulation{world, {.gravity = {0, 0, 0}}};
            york::engine::LuauRuntime runtime{world, simulation};
            const std::string setup = runtime.execute(
                "game.World.Gravity = Vector3.new(0, -3.5, 1)", "gravity_set.luau");
            if (!setup.empty()) throw std::runtime_error(setup);
            const std::string result = runtime.execute(R"(
                assert(Enum.KeyCode.W.Name == "W")
                assert(Enum.KeyCode.Space.Value > 0)
                assert(Enum.KeyCode.End.Name == "End")
                assert(Enum.KeyCode.ButtonA.Name == "ButtonA")
                assert(Enum.KeyCode.MouseButton1.Name == "MouseButton1")
                assert(Enum.KeyCode.MouseButton2.Value ~= Enum.KeyCode.MouseButton1.Value)
                assert(Enum.InputActionState.Pressed.Name == "Pressed")
                assert(Enum.InputActionState.DirectionChanged.Name == "DirectionChanged")
                assert(Enum.GamepadAxis.LeftX.Name == "LeftX")
                assert(Enum.MouseBehavior.LockCenter.Name == "LockCenter")
                assert(Enum.MouseBehavior.LockCurrentPosition.Value ~= Enum.MouseBehavior.Default.Value)
                local gravity = game.World.Gravity
                assert(gravity == Vector3.new(0, -3.5, 1))
            )", "enum_gravity.luau");
            if (!result.empty()) throw std::runtime_error(result);
            const std::string invalid = runtime.execute(
                "assert(not pcall(function() game.World.Gravity = 'down' end))",
                "gravity_invalid.luau");
            if (!invalid.empty()) throw std::runtime_error(invalid);
            const std::string refresh = runtime.execute(R"(
                local world = game.World
                world.Gravity = Vector3.new(0, -6.5, 0)
                assert(world.Gravity == Vector3.new(0, -6.5, 0), "World.Gravity read did not refresh")
            )", "gravity_refresh.luau");
            if (!refresh.empty()) throw std::runtime_error(refresh);
            const auto gravity = simulation.gravity();
            check(gravity.y == -6.5f && gravity.z == 0.0f,
                  "World.Gravity did not reach the simulation");
        }

        {
            york::engine::World world;
            york::engine::physics::Simulation simulation{world, {.gravity = {0, 0, 0}}};
            york::engine::LuauRuntime runtime{world, simulation};
            const std::string result = runtime.execute(R"(
                local marker = Instance.new("Instance")
                marker.Name = ""
                marker.Parent = game.World
                task.spawn(function(a, b)
                    marker.Name ..= a .. b
                    local elapsed = task.wait(0.5)
                    marker.Name ..= string.format("|%.2f", elapsed)
                end, "a", "b")
                assert(marker.Name == "ab")
                task.defer(function() marker.Name ..= "d" end)
                task.delay(0.25, function() marker.Name ..= "x" end)
                assert(not pcall(function() task.wait(1) end))
                task.synchronize()
                task.desynchronize()
            )", "task.luau");
            if (!result.empty()) throw std::runtime_error(result);
            york::engine::Instance *marker = world.children().front();
            check(marker->name() == "ab", "task.spawn did not run synchronously");
            runtime.heartbeat(0.1f);
            check(marker->name() == "abd", "task.defer did not run on the next heartbeat");
            runtime.heartbeat(0.2f);
            check(marker->name() == "abdx", "task.delay did not wait for its duration");
            runtime.heartbeat(0.3f);
            check(marker->name() == "abdx|0.10", "task.wait did not resume with elapsed time");
            check(runtime.takeDiagnostics().empty(), "task produced an unexpected diagnostic");
        }

        {
            FakeInputDevice device;
            york::engine::InputService service{device};
            std::vector<york::engine::InputActionChange> changes;
            const auto connection = service.ActionChanged.connect(
                [&changes](const york::engine::InputActionChange &change) { changes.push_back(change); });

            service.registerAction("Jump", {.keys = {york::input::KeyCode::Space}});
            device.held.insert(york::input::KeyCode::Space);
            service.update(0.1f);
            check(changes.size() == 1 && changes.front().state == york::engine::InputActionState::Pressed &&
                  service.isActionDown("Jump"), "single-key action did not press");

            device.held.erase(york::input::KeyCode::Space);
            changes.clear();
            service.update(0.1f);
            check(changes.size() == 2 && changes[0].state == york::engine::InputActionState::Released &&
                  changes[1].state == york::engine::InputActionState::Tapped,
                  "tap did not follow release within the threshold");
            check(!service.isActionDown("Jump"), "released action still reads down");

            service.registerAction("Sprint", {.keys = {york::input::KeyCode::LeftShift,
                                                       york::input::KeyCode::ButtonA}});
            device.held.insert(york::input::KeyCode::ButtonA);
            changes.clear();
            service.update(0.016f);
            check(changes.size() == 1 && changes.front().state == york::engine::InputActionState::Pressed,
                  "gamepad alternative key did not press");
            device.held.insert(york::input::KeyCode::LeftShift);
            changes.clear();
            service.update(0.016f);
            check(changes.empty() && service.isActionDown("Sprint"),
                  "holding a second alternative key changed action state");
            device.held.erase(york::input::KeyCode::ButtonA);
            service.update(0.016f);
            check(service.isActionDown("Sprint"), "action released while an alternative key was held");
            device.held.erase(york::input::KeyCode::LeftShift);
            changes.clear();
            service.update(0.016f);
            check(changes.size() == 2 &&
                  changes[0].state == york::engine::InputActionState::Released &&
                  changes[1].state == york::engine::InputActionState::Tapped,
                  "action did not release and tap after every key was released");

            static_assert(york::input::isGamepadKeyCode(york::input::KeyCode::ButtonA));
            static_assert(york::input::isGamepadKeyCode(york::input::KeyCode::ButtonDpadRight));
            static_assert(!york::input::isGamepadKeyCode(york::input::KeyCode::MouseButton1));
            static_assert(york::input::isMouseKeyCode(york::input::KeyCode::MouseButton5));
            static_assert(!york::input::isMouseKeyCode(york::input::KeyCode::ButtonDpadRight));
            static_assert(york::input::glfwKey(york::input::KeyCode::MouseButton1) == -1);
            static_assert(york::input::glfwKey(york::input::KeyCode::Space) == GLFW_KEY_SPACE);
            static_assert(york::input::glfwMouseButton(york::input::KeyCode::MouseButton1) == GLFW_MOUSE_BUTTON_LEFT);
            static_assert(york::input::glfwMouseButton(york::input::KeyCode::MouseButton2) == GLFW_MOUSE_BUTTON_RIGHT);
            static_assert(york::input::glfwMouseButton(york::input::KeyCode::MouseButton3) == GLFW_MOUSE_BUTTON_MIDDLE);
            static_assert(york::input::glfwMouseButton(york::input::KeyCode::ButtonA) == -1);
            static_assert(york::input::glfwMouseButton(york::input::KeyCode::Space) == -1);

            service.registerAction("Fire", {.keys = {york::input::KeyCode::MouseButton1}});
            device.held.insert(york::input::KeyCode::MouseButton1);
            changes.clear();
            service.update(0.016f);
            check(changes.size() == 1 && changes.front().state == york::engine::InputActionState::Pressed,
                  "mouse button did not press its action");
            check(service.isKeyDown(york::input::KeyCode::MouseButton1) && service.isActionDown("Fire"),
                  "held mouse button did not read down");
            device.held.erase(york::input::KeyCode::MouseButton1);
            changes.clear();
            service.update(0.016f);
            check(changes.size() == 2 &&
                  changes[0].state == york::engine::InputActionState::Released &&
                  changes[1].state == york::engine::InputActionState::Tapped &&
                  !service.isActionDown("Fire"),
                  "mouse button action did not release and tap");
            check(service.unregisterAction("Fire"), "mouse button action was not registered");

            check(service.mouseBehavior() == york::input::MouseBehavior::Default && !service.isMouseCaptured(),
                  "mouse did not start with the default behavior");
            service.setMouseBehavior(york::input::MouseBehavior::LockCurrentPosition);
            check(service.mouseBehavior() == york::input::MouseBehavior::LockCurrentPosition &&
                  !service.isMouseCaptured(),
                  "locking in place reported the mouse as captured");
            service.setMouseCaptured(true);
            check(service.mouseBehavior() == york::input::MouseBehavior::LockCenter && service.isMouseCaptured(),
                  "capturing the mouse did not replace the in-place lock");
            service.setMouseBehavior(york::input::MouseBehavior::LockCurrentPosition);
            check(!service.isMouseCaptured(), "locking in place did not replace the capture");
            service.setMouseCaptured(false);
            check(service.mouseBehavior() == york::input::MouseBehavior::Default,
                  "releasing capture did not clear the in-place lock");

            service.registerAction("Move", {.directional = york::engine::InputActionBinding::Directional{
                .up = york::input::KeyCode::W,
                .down = york::input::KeyCode::S,
                .left = york::input::KeyCode::A,
                .right = york::input::KeyCode::D,
            }});
            device.held = {york::input::KeyCode::W};
            changes.clear();
            service.update(0.016f);
            check(changes.size() == 2 &&
                  changes[0].state == york::engine::InputActionState::Pressed &&
                  changes[1].state == york::engine::InputActionState::DirectionChanged &&
                  changes[0].direction.y == 1.0f,
                  "directional action did not press and report its axis");
            device.held.insert(york::input::KeyCode::D);
            changes.clear();
            service.update(0.016f);
            check(changes.size() == 1 &&
                  changes.front().state == york::engine::InputActionState::DirectionChanged &&
                  std::abs(changes.front().direction.x - 0.7071f) < 0.001f,
                  "diagonal direction was not normalized");
            check(service.setActionEnabled("Move", false), "failed to disable an action");
            changes.clear();
            service.update(0.016f);
            check(!service.isActionDown("Move") && !changes.empty() &&
                  changes.front().state == york::engine::InputActionState::DirectionChanged,
                  "disabled action did not release or zero its direction");

            bool rejected = false;
            try { service.registerAction("Bad", {.keys = {york::input::KeyCode::Unknown}}); }
            catch (const std::invalid_argument &) { rejected = true; }
            check(rejected, "action with an unknown key was accepted");
            check(service.unregisterAction("Sprint"), "unregisterAction returned false for a live action");
            check(!service.unregisterAction("Sprint"), "unregisterAction returned true for a missing action");
            connection.disconnect();
        }

        {
            york::engine::World world;
            york::engine::physics::Simulation simulation{world, {.gravity = {0, 0, 0}}};
            FakeInputDevice device;
            york::engine::InputService service{device};
            york::engine::LuauRuntime runtime{world, simulation};
            runtime.setInput(service);
            const std::string result = runtime.execute(R"(
                local input = game.InputService
                assert(game:GetService("InputService") == input)
                local marker = Instance.new("Instance")
                marker.Name = ""
                marker.Parent = game.World
                input:RegisterAction("Jump", { Keys = { Enum.KeyCode.Space, Enum.KeyCode.ButtonA } })
                assert(input:HasAction("Jump"))
                input:RegisterAction("Single", Enum.KeyCode.L)
                assert(input:UnregisterAction("Single"))
                assert(not input:HasAction("Single"))
                assert(not pcall(function() input:RegisterAction("Bad", "Space") end))
                input.ActionChanged:Connect(function(action, state, direction)
                    marker.Name ..= action .. ":" .. state.Name .. ";"
                end)
                input:OnActionPress("Jump"):Connect(function(action, state)
                    marker.Name ..= "press:" .. action .. ";"
                end)
                input:OnKeyPress(Enum.KeyCode.Space):Connect(function(name)
                    marker.Name ..= "key:" .. name .. ";"
                end)
                input:RegisterAction("Fire", Enum.KeyCode.MouseButton1)
                assert(input:HasAction("Fire"))
                assert(input:IsKeyDown(Enum.KeyCode.MouseButton1) == false)
                input:OnKeyPress(Enum.KeyCode.MouseButton1):Connect(function(name)
                    marker.Name ..= "key:" .. name .. ";"
                end)
                assert(input:GetMouseBehavior() == Enum.MouseBehavior.Default)
                input:SetMouseBehavior(Enum.MouseBehavior.LockCurrentPosition)
                assert(input:GetMouseBehavior() == Enum.MouseBehavior.LockCurrentPosition)
                assert(not input:IsMouseCaptured())
                input:SetMouseBehavior(Enum.MouseBehavior.LockCenter)
                assert(input:IsMouseCaptured())
                input:SetMouseCaptured(false)
                assert(input:GetMouseBehavior() == Enum.MouseBehavior.Default)
                assert(not pcall(function() input:SetMouseBehavior("LockCenter") end))
                assert(not pcall(function() input:SetMouseBehavior(Enum.KeyCode.Space) end))
            )", "input.luau");
            if (!result.empty()) throw std::runtime_error(result);
            device.pressed.insert(york::input::KeyCode::Space);
            device.held.insert(york::input::KeyCode::Space);
            service.update(0.05f);
            york::engine::Instance *marker = world.children().front();
            check(marker->name() == "key:Space;Jump:Pressed;press:Jump;",
                  "input signals did not deliver key, action, and press events in order");
            device.pressed.clear();
            device.held.erase(york::input::KeyCode::Space);
            service.update(0.05f);
            check(marker->name() ==
                  "key:Space;Jump:Pressed;press:Jump;Jump:Released;Jump:Tapped;",
                  "input signals did not deliver release and tap states");
            device.pressed = {york::input::KeyCode::MouseButton1};
            device.held = {york::input::KeyCode::MouseButton1};
            service.update(0.05f);
            check(marker->name().ends_with("key:MouseButton1;Fire:Pressed;"),
                  "mouse button did not deliver key and action events through the bridge");
            check(runtime.execute("assert(game.InputService:IsKeyDown(Enum.KeyCode.MouseButton1))",
                                  "mouse_down.luau").empty(),
                  "IsKeyDown did not report a held mouse button");
            check(runtime.takeDiagnostics().empty(), "input callbacks produced diagnostics");
        }

        {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            const auto root = std::filesystem::current_path() /
                              ("luau-fs-test-" + std::to_string(stamp));
            std::filesystem::create_directory(root);
            try {
                york::engine::FileSystemService fileSystem{root};
                york::engine::World world;
                york::engine::physics::Simulation simulation{world, {.gravity = {0, 0, 0}}};
                york::engine::LuauRuntime runtime{world, simulation};
                runtime.setFileSystem(fileSystem);
                const std::string result = runtime.execute(R"(
                    local fs = game:GetService("FileSystem")
                    assert(fs == game.FileSystem)
                    fs:WriteFile("data.txt", "hello")
                    fs:AppendFile("data.txt", " world")
                    assert(fs:ReadFile("data.txt") == "hello world")
                    assert(fs:FileExists("data.txt"))
                    assert(fs:GetFileSize("data.txt") == 11)
                    fs:CreateDirectory("nested")
                    fs:WriteFile("nested/child.txt", "child")
                    local list = fs:ListDirectory(".")
                    assert(#list == 2 and list[1] == "data.txt" and list[2] == "nested")
                    assert(not pcall(function() fs:WriteFile("../escape.txt", "no") end))
                    assert(not pcall(function() fs:ReadFile("/etc/passwd") end))
                    assert(not pcall(function() fs:CreateDirectory("/absolute") end))
                )", "file_system.luau");
                if (!result.empty()) throw std::runtime_error(result);
                std::ifstream file{root / "data.txt", std::ios::binary};
                const std::string contents{std::istreambuf_iterator<char>{file}, {}};
                check(contents == "hello world", "script did not write the sandboxed file");
                check(std::filesystem::is_regular_file(root / "nested/child.txt"),
                      "script did not create a nested file");
            } catch (...) {
                std::error_code error;
                std::filesystem::remove_all(root, error);
                throw;
            }
            std::error_code error;
            std::filesystem::remove_all(root, error);
        }
    } catch (const std::exception &error) {
        std::cerr << "LuauRuntimeTest: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
