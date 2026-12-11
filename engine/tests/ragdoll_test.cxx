// Ragdollshit, headless.
//
//   RagdollTest                          the regression test (ctest): the rig stands,
//                                        goes limp, comes round, and gets up again
//   RagdollTest <manifest> <seconds> [workers]
//                                        runs a project's entry script (a fixture)
//                                        for that much simulated time, no window, then
//                                        prints per-tick cost and a hash of every Part's
//                                        pose (equal hashes: bit-identical simulation)
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>

#include "assets/gltf_importer.hxx"
#include "engine/animation/animation_document.hxx"
#include "engine/animation/animation_system.hxx"
#include "engine/animation/motion_database.hxx"
#include "engine/animation/skeleton.hxx"
#include "engine/audio/audio_assets.hxx"
#include "engine/audio/audio_service.hxx"
#include "engine/core/world/world.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/project/asset_database.hxx"
#include "engine/project/project.hxx"
#include "engine/render/camera_instance.hxx"
#include "engine/render/part_instance.hxx"
#include "engine/scene/scene_document.hxx"
#include "engine/scripting/luau_runtime.hxx"
#include "engine/fluid/fluid_system.hxx"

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
    struct RunTimes {
        double step{}; // whole fixed tick, PreSimulation scripts included
        double solver{}; // the simulation's own share of it
        double frame{}; // heartbeats
        double worstStep{};
        int worstTick{};
        int slowSteps{}; // over 5 ms
    };

    void run(york::engine::physics::Simulation &simulation, york::engine::LuauRuntime &runtime, const int ticks,
             york::engine::AudioService *audio = nullptr, RunTimes *times = nullptr,
             york::engine::AnimationSystem *animation = nullptr) {
        using Clock = std::chrono::steady_clock;
        const auto milliseconds = [](Clock::duration span) {
            return std::chrono::duration<double, std::milli>(span).count();
        };
        // YORK_TEST_JITTER=1: uneven frames (1-9 ticks each, a fixed
        // sequence) like a real window's variable frame rate, instead of a
        // steady 5 ticks per 60 Hz frame. =2: slow frames (20-30 fps).
        // =3: 12 fps, where the Engine caps physics at maxStepsPerFrame (16)
        // ticks, so the frame's dt runs ahead of the physics time.
        const char *jitterEnv = std::getenv("YORK_TEST_JITTER");
        const char mode = jitterEnv != nullptr ? jitterEnv[0] : '0';
        const bool jitter = mode == '1' || mode == '2' || mode == '3';
        constexpr int unevenFrames[] = {3, 7, 2, 9, 4, 1, 6, 5, 8, 2, 3, 5};
        constexpr int slowFrames[] = {12, 15, 10, 14, 11, 13};
        constexpr int cappedFrames[] = {16};
        const int *jitterFrames = mode == '2' ? slowFrames : mode == '3' ? cappedFrames : unevenFrames;
        const int jitterCount = mode == '2' ? static_cast<int>(std::size(slowFrames))
                              : mode == '3' ? 1 : static_cast<int>(std::size(unevenFrames));
        int frameIndex = 0;
        int frameTicks = jitter ? jitterFrames[0] : ticksPerFrame;
        int ticksInFrame = 0;
        for (int tick = 0; tick < ticks; ++tick) {
            const auto started = Clock::now();
            simulation.step();
            const auto stepped = Clock::now();
            if (++ticksInFrame == frameTicks) {
                const float frameDt = mode == '3' ? 1.0f / 12.0f
                                                  : static_cast<float>(frameTicks) / static_cast<float>(ticksPerSecond);
                ticksInFrame = 0;
                if (jitter) {
                    frameIndex = (frameIndex + 1) % jitterCount;
                    frameTicks = jitterFrames[frameIndex];
                }
                runtime.heartbeat(frameDt);
                if (audio) audio->update(frameDt);
                // The Engine's frame order: Heartbeat, pose (MotionMatchers,
                // then Animators), then PreRender for IK.
                if (animation) {
                    animation->update(frameDt);
                    for (const auto &message : animation->takeDiagnostics())
                        std::cerr << "RagdollTest animation: " << message << '\n';
                    runtime.preRender(frameDt);
                }
            }
            if (times) {
                const double step = milliseconds(stepped - started);
                times->step += step;
                if (step > times->worstStep) {
                    times->worstStep = step;
                    times->worstTick = tick;
                }
                if (step > 5.0) {
                    ++times->slowSteps;
                    if (std::getenv("YORK_SLOW_TICKS")) {
                        const auto &d = simulation.diagnostics();
                        std::cerr << "slow tick " << tick << " step=" << step << " sim=" << d.simulationMilliseconds
                                  << " collision=" << d.collisionMilliseconds << " solver=" << d.solverMilliseconds << '\n';
                    }
                }
                times->solver += simulation.diagnostics().simulationMilliseconds;
                times->frame += milliseconds(Clock::now() - stepped);
            }
            const auto diagnostics = runtime.takeDiagnostics();
            for (const auto &message : diagnostics) std::cerr << "RagdollTest script: " << message << '\n';
            check(diagnostics.empty(), "script diagnostics at tick " + std::to_string(tick));
        }
    }

    // FNV-1a over the raw bits of every Part's world pose, in tree order.
    std::uint64_t poseHash(york::engine::World &world) {
        std::uint64_t hash = 1469598103934665603ull;
        const auto mix = [&hash](const void *data, std::size_t size) {
            const auto *bytes = static_cast<const unsigned char *>(data);
            for (std::size_t index = 0; index < size; ++index) hash = (hash ^ bytes[index]) * 1099511628211ull;
        };
        for (auto *descendant : world.descendants()) {
            if (auto *part = dynamic_cast<york::engine::Part *>(descendant)) {
                const york::engine::PFrame pose = part->worldPFrame();
                float values[7]{pose.position.x, pose.position.y, pose.position.z,
                                pose.rotation.w, pose.rotation.x, pose.rotation.y, pose.rotation.z};
                mix(values, sizeof values);
            }
        }
        return hash;
    }

    int runFixture(const std::string &manifest, const float seconds, const unsigned workers) {
        const auto project = york::engine::ProjectManager::open(manifest);
        york::engine::World world;
        york::engine::physics::Simulation simulation{world, {.workerCount = workers}};
        // Liquid rides the physics ticks, as it does in the Engine.
        york::engine::FluidSystem fluids{world, simulation};
        auto camera = std::make_unique<york::engine::CameraInstance>();
        auto *cameraPtr = camera.get();
        world.addChild(std::move(camera));
        // Silent audio with the project's own assets: sounds are decoded and
        // tracked (so fixtures can check they play) but never heard.
        york::engine::AudioService audio{world, york::engine::AudioConfig{.backend = york::engine::AudioBackend::Null}};
        const york::engine::AssetDatabase assets{project};
        audio.setAssetProvider(york::engine::audio::fileProvider(
            [&assets, &project](const std::string_view id) -> std::optional<std::filesystem::path> {
                if (const auto source = assets.locate(id)) return project.resolve(*source);
                return std::nullopt;
            }));
        // The game player's budget (game/src/main.cxx): entry scripts load clips
        // and scenes. YORK_SCRIPT_BUDGET_MS raises it on a loaded machine.
        const char *budgetEnv = std::getenv("YORK_SCRIPT_BUDGET_MS");
        const auto budget = std::chrono::milliseconds{budgetEnv ? std::max(1L, std::atol(budgetEnv)) : 2000L};
        york::engine::LuauRuntime runtime{world, simulation, budget};
        runtime.setModuleRoot(project.resolve("src"));
        runtime.setCamera(*cameraPtr);
        runtime.setAudio(audio);
        std::shared_ptr<const york::engine::SkinnedMeshSource> human;
        std::string skinId;
        std::set<std::string> staticModels;  // ids already known to carry no skin
        const std::function<std::shared_ptr<const york::engine::SkinnedMeshSource>(std::string_view)> resolveSkin =
            [&](std::string_view id) -> std::shared_ptr<const york::engine::SkinnedMeshSource> {
            if (human && id == skinId) return human;
            if (staticModels.contains(std::string{id})) return nullptr;
            const auto source = assets.locate(id);
            if (!source) return nullptr;
            const auto bundle = york::assets::GltfImporter{}.load(project.resolve(*source));
            for (const auto &object : bundle.objects) {
                if (!object.skinIndex || *object.skinIndex >= bundle.skins.size() || object.meshIndex >= bundle.meshes.size()) continue;
                const auto &mesh = bundle.meshes[object.meshIndex];
                if (mesh.skin.empty()) continue;
                auto source = std::make_shared<york::engine::SkinnedMeshSource>();
                source->skeleton = std::make_shared<const york::engine::Skeleton>(bundle.skins[*object.skinIndex]);
                source->vertices = mesh.vertices;
                source->influences = mesh.skin;
                source->indices = mesh.indices;
                human = std::move(source);
                skinId = id;
                return human;
            }
            staticModels.emplace(id);
            return nullptr;
        };
        runtime.setPropertyContext({.simulation = &simulation, .resolveSkin = resolveSkin});
        // Animation assets, CPU only: .yorkanim / glTF clips and .yorkmotion
        // databases, resolved through the project's asset database.
        york::engine::AnimationSystem animation{world};
        runtime.setAnimationClips([&](std::string_view key) -> std::shared_ptr<const york::engine::AnimationClip> {
            const auto hash = key.find('#');
            const auto source = assets.locate(key.substr(0, hash));
            if (!source) return nullptr;
            const auto path = project.resolve(*source);
            york::types::VisualAssetBundle bundle;
            if (york::engine::isAnimationDocumentPath(path.string()))
                bundle.animations.push_back(york::engine::parseAnimationDocument(york::engine::scene::readFile(path)));
            else
                bundle = york::assets::GltfImporter{}.load(path);
            if (bundle.animations.empty()) return nullptr;
            const std::string_view selector = hash == std::string_view::npos ? std::string_view{} : key.substr(hash + 1);
            for (auto &clip : bundle.animations)
                if (selector.empty() || clip.name == selector)
                    return std::make_shared<const york::engine::AnimationClip>(std::move(clip));
            return nullptr;
        });
        runtime.setMotionDatabases([&](std::string_view id) -> std::shared_ptr<const york::engine::MotionDatabase> {
            const auto source = assets.locate(id);
            if (!source) return nullptr;
            return std::make_shared<const york::engine::MotionDatabase>(
                york::engine::MotionDatabase::parse(york::engine::scene::readFile(project.resolve(*source))));
        });
        // The startup scene, as the Engine loads it before main.luau.
        if (project.startupScene) {
            const york::engine::reflection::PropertyContext context{
                .simulation = &simulation, .resolveSkin = resolveSkin};
            auto parsed = york::engine::scene::parse(
                york::engine::scene::readFile(project.resolve(*project.startupScene)), context);
            for (const auto &warning : parsed.warnings) std::cerr << "RagdollTest scene: " << warning << '\n';
            york::engine::scene::replaceWorldContent(world, std::move(parsed), context,
                [cameraPtr](const york::engine::Instance &instance) { return &instance == cameraPtr; });
        }
        const std::string diagnostic = runtime.execute(
            york::engine::ProjectManager::readEntryScript(project), project.entryScript.generic_string());
        check(diagnostic.empty(), "entry script: " + diagnostic);
        const int ticks = static_cast<int>(seconds * ticksPerSecond);
        RunTimes times;
        run(simulation, runtime, ticks, &audio, &times, &animation);
        const double perTick = 1.0 / std::max(ticks, 1);
        std::cerr << "RagdollTest perf: ticks=" << ticks << " workers=" << workers
                  << " bodies=" << simulation.bodyCount()
                  << " constraints=" << simulation.diagnostics().activeConstraints
                  << " step=" << times.step * perTick << "ms (physics=" << times.solver * perTick
                  << " scripts+flush=" << (times.step - times.solver) * perTick << ") worstStep=" << times.worstStep
                  << "ms@" << times.worstTick << " over5ms=" << times.slowSteps << " heartbeat=" << times.frame * perTick * ticksPerFrame << "ms/frame"
                  << " realtime=" << (1000.0 / ticksPerSecond) / ((times.step + times.frame) * perTick) << "x"
                  << " hash=" << std::hex << poseHash(world) << std::dec << '\n';
        return 0;
    }

    int regression() {
        const auto project = york::engine::ProjectManager::open(YORK_RAGDOLL_PROJECT);
        york::engine::World world;
        york::engine::physics::Simulation simulation{world};
        york::engine::FluidSystem fluids{world, simulation};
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
        if (argc == 3 || argc == 4)
            return runFixture(argv[1], std::stof(argv[2]), argc == 4 ? static_cast<unsigned>(std::stoul(argv[3])) : 1u);
        if (argc != 1) {
            std::cerr << "usage: RagdollTest [<manifest> <seconds> [workers]]\n";
            return 2;
        }
        return regression();
    } catch (const std::exception &error) {
        std::cerr << "RagdollTest: " << error.what() << '\n';
        return 1;
    }
}
