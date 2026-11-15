// Ragdollshit, headless.
//
//   RagdollTest                          the regression test (ctest): the rig stands,
//                                        goes limp, comes round, and gets up again
//   RagdollTest <manifest> <seconds>     runs a project's entry script (a fixture)
//                                        for that much simulated time, no window
#include <chrono>
#include <cmath>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

#include "engine/core/world/world.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/project/project.hxx"
#include "engine/render/camera_instance.hxx"
#include "engine/render/part_instance.hxx"
#include "engine/scripting/luau_runtime.hxx"

namespace {
    constexpr int ticksPerSecond = 300;
    constexpr int ticksPerFrame = 5; // a 60 Hz heartbeat

    void check(const bool condition, const std::string &message) {
        if (!condition) throw std::runtime_error(message);
    }

    bool finite(const glm::vec3 value) {
        return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
    }

    // Steps the simulation, with a heartbeat every few ticks, and fails on the
    // first script diagnostic.
    void run(york::engine::physics::Simulation &simulation, york::engine::LuauRuntime &runtime, const int ticks) {
        for (int tick = 0; tick < ticks; ++tick) {
            simulation.step();
            if (tick % ticksPerFrame == ticksPerFrame - 1) runtime.heartbeat(1.0f / 60.0f);
            const auto diagnostics = runtime.takeDiagnostics();
            for (const auto &message : diagnostics) std::cerr << "RagdollTest script: " << message << '\n';
            check(diagnostics.empty(), "script diagnostics at tick " + std::to_string(tick));
        }
    }

    int runFixture(const std::string &manifest, const float seconds) {
        const auto project = york::engine::ProjectManager::open(manifest);
        york::engine::World world;
        york::engine::physics::Simulation simulation{world};
        auto camera = std::make_unique<york::engine::CameraInstance>();
        auto *cameraPtr = camera.get();
        world.addChild(std::move(camera));
        york::engine::LuauRuntime runtime{world, simulation, std::chrono::milliseconds{750}};
        runtime.setModuleRoot(project.resolve("src"));
        runtime.setCamera(*cameraPtr);
        const std::string diagnostic = runtime.execute(
            york::engine::ProjectManager::readEntryScript(project), project.entryScript.generic_string());
        check(diagnostic.empty(), "entry script: " + diagnostic);
        run(simulation, runtime, static_cast<int>(seconds * ticksPerSecond));
        return 0;
    }

    int regression() {
        const auto project = york::engine::ProjectManager::open(YORK_RAGDOLL_PROJECT);
        york::engine::World world;
        york::engine::physics::Simulation simulation{world};
        york::engine::LuauRuntime runtime{world, simulation, std::chrono::milliseconds{750}};
        // The project manifest owns the module root; the runtime never scans the
        // working directory or the repository on its own.
        runtime.setModuleRoot(project.resolve("src"));

        // The script checks itself as it goes and raises an error on failure,
        // which surfaces here as a script diagnostic.
        const std::string diagnostic = runtime.execute(R"(
            local Proportions = require("core/proportions")
            local Rig = require("rig/rig")
            local Controller = require("controller/controller")
            assert(require("rig/rig") == Rig)

            local floor = Instance.new("Part")
            floor.Name = "Ground"
            floor.Size = Vector3.new(20, 1, 20)
            floor.Position = Vector3.new(0, -0.5, 0)
            floor.Parent = game.World

            local spec = Proportions.fromHeight(1.8)
            assert(spec.standHeight > 0.8 and spec.standHeight < 1.2)
            local rig = Rig.new(spec, Vector3.new(0, 0, 0))
            assert(rig:part("Pelvis").Shape == "Capsule")
            local ankle = rig:anchor("Ankle.L")
            assert(ankle.y > 0.0 and ankle.y < 0.2)
            assert(rig:anchor("Hip.L").y > 0.8)

            local controller = Controller.new(rig)
            local still = { move = Vector3.new(0, 0, 0), yaw = 0, pitch = 0, sprint = false, crouch = false }
            controller:setIntent(still)
            local elapsed, stage = 0, "stand"
            game:GetService("RunService").PreSimulation:Connect(function(delta: number)
                elapsed += delta
                controller:physicsStep(delta)
                local pelvis = rig:part("Pelvis").Position
                if stage == "stand" and elapsed >= 4 then
                    assert(controller.mode == "Upright", "fell while standing: " .. controller:status())
                    assert(pelvis.y > 0.8, "sagged while standing: " .. controller:status())
                    assert(math.abs(pelvis.x) < 0.2 and math.abs(pelvis.z) < 0.2, "drifted while standing")
                    controller:toggleLimp()
                    stage = "limp"
                elseif stage == "limp" and elapsed >= 6 then
                    assert(pelvis.y < 0.6, "limp rig did not collapse: " .. controller:status())
                    controller:toggleLimp()
                    stage = "getup"
                elseif stage == "getup" then
                    assert(controller.mode ~= "Limp", "still limp after toggling back")
                    if controller.mode == "Upright" and pelvis.y > 0.8 then
                        print(string.format("RAGDOLL_TEST stood up after %.1f s", elapsed - 6))
                        stage = "standing"
                    end
                    assert(elapsed < 36, "did not get up within 30 s: " .. controller:status())
                elseif stage == "standing" and elapsed >= 40 then
                    assert(controller.mode == "Upright", "fell again after getting up: " .. controller:status())
                    stage = "done"
                end
            end)
        )", "ragdoll_test.luau");
        check(diagnostic.empty(), diagnostic);

        york::engine::Part *pelvis = nullptr;
        for (auto *descendant : world.descendants()) {
            if (auto *part = dynamic_cast<york::engine::Part *>(descendant);
                part != nullptr && part->name() == "Pelvis") {
                pelvis = part;
                break;
            }
        }
        check(pelvis != nullptr, "Luau rig did not create a native Pelvis Part");
        simulation.step();
        const auto constraints = simulation.diagnostics().activeConstraints;
        check(constraints > 0, "rig joints were not registered with the physics simulation");

        run(simulation, runtime, 41 * ticksPerSecond);
        check(simulation.diagnostics().activeConstraints == constraints, "a rig joint broke");
        const float anchorError = simulation.diagnostics().maxAnchorError;
        std::cerr << "RagdollTest anchorError=" << anchorError << '\n';
        check(anchorError < 0.02f, "rig joints stretched apart");
        for (auto *descendant : world.descendants()) {
            if (auto *part = dynamic_cast<york::engine::Part *>(descendant))
                check(finite(part->worldPosition()), "rig produced a non-finite Part position");
        }

        // The project entry script starts cleanly without a window.
        york::engine::World entryWorld;
        york::engine::physics::Simulation entrySimulation{entryWorld};
        auto camera = std::make_unique<york::engine::CameraInstance>();
        auto *cameraPtr = camera.get();
        entryWorld.addChild(std::move(camera));
        york::engine::LuauRuntime entryRuntime{entryWorld, entrySimulation, std::chrono::milliseconds{750}};
        entryRuntime.setModuleRoot(project.resolve("src"));
        entryRuntime.setCamera(*cameraPtr);
        const std::string entryDiagnostic = entryRuntime.execute(
            york::engine::ProjectManager::readEntryScript(project), project.entryScript.generic_string());
        check(entryDiagnostic.empty(), "entry script: " + entryDiagnostic);
        run(entrySimulation, entryRuntime, 300);
        return 0;
    }
}

int main(int argc, char **argv) {
    try {
        if (argc == 3) return runFixture(argv[1], std::stof(argv[2]));
        if (argc != 1) {
            std::cerr << "usage: RagdollTest [<manifest> <seconds>]\n";
            return 2;
        }
        return regression();
    } catch (const std::exception &error) {
        std::cerr << "RagdollTest: " << error.what() << '\n';
        return 1;
    }
}
