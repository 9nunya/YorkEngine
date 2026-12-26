#include "engine/physics/detail/workers.hxx"
#include "engine/render/machine_rating.hxx"
#include "engine/core/engine.hxx"

#include "engine/assets/asset_ids.hxx"
#include "engine/net/crypto.hxx"

#include <filesystem>
#include <cmath>
#include <algorithm>
#include <array>
#include <cstdio>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <pthread/qos.h>
#include <sys/sysctl.h>
#endif

#include <glm/gtx/quaternion.hpp>

#include "assets/gltf_importer.hxx"
#include "assets/obj_importer.hxx"
#include "types/mesh_lod.hxx"
#include "types/texture_mips.hxx"
#include "engine/animation/animation_document.hxx"
#include "engine/assets/process_memory.hxx"
#include "engine/audio/audio_assets.hxx"
#include "assets/image_decode.hxx"
#include "engine/project/asset_database.hxx"
#include "engine/render/mesh_part_instance.hxx"
#include "engine/pack/cooked_assets.hxx"
#include "engine/render/graphics_service.hxx"
#include "engine/ui/gui_object.hxx"
#include "engine/ui/shell_service.hxx"
#include "engine/fluid/water_body.hxx"
#include "engine/render/primitive_meshes.hxx"
#include "engine/render/vegetation_assets.hxx"
#include "engine/scene/scene_document.hxx"

namespace york::engine {
    namespace {
        // Opt-in CPU frame breakdown (YORK_FRAME_TIMING=1) for the overlapped
        // loop. The simulation sections are written by the sim worker between
        // launchSimJob and joinSimJob; the main thread only reads them after
        // the join, so no section is touched by two threads at once. Prints
        // averages and frame-time percentiles to stderr once a second.
        class CpuFrameProfiler {
        public:
            enum Section : int {
                Poll, Submit, Assets, JoinWait, Gather, SimJob,
                Physics, Fluids, Heartbeat, Animation, PreRender, Audio, Ui, Prepare, kSections
            };

            static CpuFrameProfiler &instance() {
                static CpuFrameProfiler profiler;
                return profiler;
            }

            [[nodiscard]] bool enabled() const { return enabled_; }

            void add(const Section section, const double ms) { sections_[section] += ms; }
            // From reading the input to the GPU being done with the frame it shaped.
            void addInputDelay(const double ms) { inputDelayMs_ += ms; }
            void addTicks(const double ran, const double dropped) { ticks_ += ran; dropped_ += dropped; }

            // What the ticks have cost so far; the line shows the last second's, per tick.
            void setTickCosts(const physics::SimulationCosts &costs, const std::size_t islands) {
                costs_ = costs;
                islands_ = islands;
            }

            void endFrame(const double frameMs) {
                static constexpr const char *kNames[kSections] = {
                    "poll", "submit", "assets", "joinWait", "gather", "simJob",
                    "physics", "fluids", "heartbeat", "animation", "preRender", "audio", "ui", "prepareRender"};
                frameMs_.push_back(frameMs);
                const auto now = std::chrono::steady_clock::now();
                ++frame_;
                // An average hides a stutter: every frame over
                // YORK_FRAME_SPIKES milliseconds says where its time went.
                const double took = std::chrono::duration<double, std::milli>(now - lastFrame_).count();
                lastFrame_ = now;
                if (spikeMs_ > 0.0 && took > spikeMs_) {
                    std::fprintf(stderr, "[spike] frame %llu took %.1f ms |", static_cast<unsigned long long>(frame_), took);
                    for (int i = 0; i < kSections; ++i)
                        if (const double ms = sections_[i] - before_[i]; ms > 0.3)
                            std::fprintf(stderr, " %s %.1f", kNames[i], ms);
                    std::fprintf(stderr, "\n");
                }
                before_ = sections_;
                if (now - lastReport_ < std::chrono::seconds{1})
                    return;
                const double n = static_cast<double>(frameMs_.size());
                std::vector<double> sorted = frameMs_;
                std::sort(sorted.begin(), sorted.end());
                const auto pct = [&](const double p) {
                    return sorted[std::min(sorted.size() - 1, static_cast<std::size_t>(p * sorted.size()))];
                };
                std::fprintf(stderr, "[cpu] %.1f fps frame p50 %.2f p95 %.2f p99 %.2f max %.2f ms |",
                             n / std::chrono::duration<double>(now - lastReport_).count(), pct(0.5), pct(0.95),
                             pct(0.99), sorted.back());
                for (int i = 0; i < kSections; ++i)
                    std::fprintf(stderr, " %s %.2f", kNames[i], sections_[i] / n);
                // Dropped: how much slower than life the second went by.
                const double physicsMs = sections_[6];
                std::fprintf(stderr, " | ticks %.1f of %.2f ms, dropped %.0f%% | input to picture %.1f\n", ticks_ / n,
                             ticks_ > 0.0 ? physicsMs / ticks_ : 0.0,
                             100.0 * dropped_ / std::chrono::duration<double>(now - lastReport_).count(), inputDelayMs_ / n);
                if (ticks_ > 0.0) {
                    const auto &a = costsBefore_, &b = costs_;
                    std::fprintf(stderr, "[tick] scripts before %.3f muscles %.3f setup %.3f collision %.3f solver %.3f between %.3f "
                                         "writeback %.3f scripts after %.3f ms | islands %zu\n",
                                 (b.before - a.before) / ticks_, (b.muscles - a.muscles) / ticks_, (b.setup - a.setup) / ticks_,
                                 (b.collision - a.collision) / ticks_, (b.solver - a.solver) / ticks_,
                                 (b.between - a.between) / ticks_, (b.writeback - a.writeback) / ticks_,
                                 (b.after - a.after) / ticks_, islands_);
                }
                costsBefore_ = costs_;
                ticks_ = dropped_ = 0.0;
                inputDelayMs_ = 0.0;
                sections_.fill(0.0);
                before_.fill(0.0);
                frameMs_.clear();
                lastReport_ = now;
            }

        private:
            CpuFrameProfiler() : enabled_{std::getenv("YORK_FRAME_TIMING") != nullptr} {
                if (const char *spikes = std::getenv("YORK_FRAME_SPIKES"); spikes != nullptr) {
                    spikeMs_ = std::strtod(spikes, nullptr);
                    enabled_ = enabled_ || spikeMs_ > 0.0;
                }
            }

            bool enabled_;
            double spikeMs_{0.0}, inputDelayMs_{0.0}, ticks_{0.0}, dropped_{0.0};
            physics::SimulationCosts costs_{}, costsBefore_{};
            std::size_t islands_{0};
            std::uint64_t frame_{0};
            std::array<double, kSections> sections_{}, before_{};
            std::chrono::steady_clock::time_point lastFrame_{std::chrono::steady_clock::now()};
            std::vector<double> frameMs_;
            std::chrono::steady_clock::time_point lastReport_{std::chrono::steady_clock::now()};
        };

        // Charges the enclosing scope to one CpuFrameProfiler section.
        class CpuSection {
        public:
            explicit CpuSection(const CpuFrameProfiler::Section section)
                : section_{section}, on_{CpuFrameProfiler::instance().enabled()} {
                if (on_)
                    start_ = std::chrono::steady_clock::now();
            }
            ~CpuSection() {
                if (on_)
                    CpuFrameProfiler::instance().add(
                        section_, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start_).count());
            }
            CpuSection(const CpuSection &) = delete;
            CpuSection &operator=(const CpuSection &) = delete;

        private:
            CpuFrameProfiler::Section section_;
            bool on_;
            std::chrono::steady_clock::time_point start_{};
        };

        // Physical performance cores, so the physics workers never land on the
        // efficiency cores that spike the per-tick time. sysctl gives the exact
        // P-core count on Apple silicon; elsewhere the logical count is the best
        // portable estimate.
        unsigned performanceCoreCount() {
#if defined(__APPLE__)
            int cores = 0;
            std::size_t size = sizeof(cores);
            if (sysctlbyname("hw.perflevel0.physicalcpu", &cores, &size, nullptr, 0) == 0 && cores > 0)
                return static_cast<unsigned>(cores);
#endif
            const unsigned logical = std::thread::hardware_concurrency();
            return logical > 0 ? logical : 1;
        }
    }

    unsigned defaultPhysicsWorkerCount() {
        // An explicit operator override wins outright (clamped only to a sane
        // ceiling), so a machine with more usable cores can be told to use them.
        if (const char *override = std::getenv("YORK_PHYSICS_WORKERS")) {
            char *end = nullptr;
            const long value = std::strtol(override, &end, 10);
            if (end != override && value >= 1)
                return static_cast<unsigned>(std::min<long>(value, 64));
        }
        return std::clamp(performanceCoreCount(), 1u, 4u);
    }

    unsigned defaultAssetThreads() {
        if (const char *sync = std::getenv("YORK_SYNC_ASSETS"); sync != nullptr && sync[0] == '1')
            return 0;
        return std::clamp(std::thread::hardware_concurrency(), 2u, 7u) - 1u;
    }

    namespace {
        // "<asset id>" or "<asset id>#<n>" -> the file's ID and mesh index. False for a bad suffix.
        bool splitAssetKey(const std::string_view key, std::string_view &assetId, std::size_t &index) {
            assetId = key;
            index = 0;
            const auto hash = key.find('#');
            if (hash == std::string_view::npos)
                return true;
            assetId = key.substr(0, hash);
            for (const char digit : key.substr(hash + 1)) {
                if (digit < '0' || digit > '9')
                    return false;
                index = index * 10 + static_cast<std::size_t>(digit - '0');
            }
            return true;
        }

        // Reads and decodes a model file on any thread: CPU only.
        std::optional<types::VisualAssetBundle> decodeBundleFile(const std::filesystem::path &source) {
            const std::string extension = source.extension().string();
            if (extension == ".gltf" || extension == ".glb")
                return assets::GltfImporter{}.load(source);
            if (extension == ".obj")
                return assets::ObjImporter{}.load(source);
            if (isAnimationDocumentPath(source.string())) {
                std::ifstream file{source, std::ios::binary};
                if (!file)
                    throw std::runtime_error("cannot read animation: " + source.generic_string());
                const std::string text{std::istreambuf_iterator<char>{file}, {}};
                types::VisualAssetBundle bundle;
                bundle.name = source.stem().string();
                bundle.animations.push_back(parseAnimationDocument(text));
                return bundle;
            }
            return std::nullopt;
        }

        bool isModelExtension(const std::string &extension) {
            return extension == ".gltf" || extension == ".glb" || extension == ".obj" || extension == ".yorkanim";
        }

        bool isPictureExtension(std::string extension) {
            std::ranges::transform(extension, extension.begin(), [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return extension == ".png" || extension == ".jpg" || extension == ".jpeg" || extension == ".tga" || extension == ".bmp";
        }

        // Every 8-4-4-4-12 hexadecimal ID in `text` (what an asset ID looks like in a scene or script).
        std::uint64_t bundleGpuBytes(const types::VisualAssetBundle &bundle) {
            std::uint64_t bytes = 0;
            for (const types::MeshData &mesh : bundle.meshes)
                bytes += mesh.vertices.size() * sizeof(types::Vertex) + mesh.indices.size() * sizeof(std::uint32_t);
            for (const types::ImageData &image : bundle.images)
                bytes += image.rgbaPixels.size() + image.rgbaPixels.size() / 3;   // with its mip chain
            return bytes;
        }
    }

    void configurePlayerPhysics(physics::Simulation &simulation) {
        auto settings = simulation.settings();
        settings.workerCount = defaultPhysicsWorkerCount();
        settings.frameBudgetSeconds = 1.0f / 40.0f;
        // Four substeps per 300 Hz tick. Simulation::setSettings still
        // honours YORK_PHYSICS_SUBSTEPS for higher-precision runs.
        settings.substeps = 4;
        settings.measureJoints = false;
        simulation.setSettings(settings);
    }

    namespace {
        // Rendered tests keep game.Input bindings without a native device.
        class OffscreenInput final : public input::InputDevice {
        public:
            bool isKeyDown(input::KeyCode) const override { return false; }
            bool wasKeyPressed(input::KeyCode) const override { return false; }
            float gamepadAxis(input::GamepadAxis) const override { return 0.0f; }
            glm::vec2 consumeMouseDelta() override { return {}; }
            glm::vec2 consumeScrollDelta() override { return {}; }
            glm::vec2 mousePosition() const override { return {}; }
            bool isMouseCaptured() const override { return behavior_ == input::MouseBehavior::LockCenter; }
            void setMouseCaptured(bool captured) override {
                behavior_ = captured ? input::MouseBehavior::LockCenter : input::MouseBehavior::Default;
            }
            input::MouseBehavior mouseBehavior() const override { return behavior_; }
            void setMouseBehavior(input::MouseBehavior behavior) override { behavior_ = behavior; }
        private:
            input::MouseBehavior behavior_{input::MouseBehavior::Default};
        };
    }

    Engine::Engine(EngineConfig config)
        : window_{config.headless || config.offscreen ? nullptr
                      : std::make_unique<platform::Window>(config.windowWidth, config.windowHeight,
                                                           config.windowTitle, config.windowVisible)},
          visualEngine_{config.headless ? nullptr : window_ ? std::make_unique<render::VisualEngine>(*window_)
                      : std::make_unique<render::VisualEngine>(vk::Extent2D{
                          static_cast<std::uint32_t>(std::max(config.windowWidth, 1)),
                          static_cast<std::uint32_t>(std::max(config.windowHeight, 1))})},
          visualScene_{world_},
          animation_{world_},
          environment_{world_},
          simulation_{world_},
          landscape_{world_, &simulation_},
          fluids_{world_, simulation_},
          particles_{world_, simulation_},
          waters_{world_, simulation_},
          inputDevice_{window_ ? std::make_unique<input::WindowInputDevice>(window_->input(), window_->gamepad()) : nullptr},
          offscreenInput_{config.offscreen && !config.headless ? std::make_unique<OffscreenInput>() : nullptr},
          scripting_{std::make_unique<LuauRuntime>(world_, simulation_, config.scriptExecutionBudget)},
          headless_{config.headless},
          moduleRoot_{config.moduleRoot},
          ambientColor_{config.ambientColor} {
        platform::boot::mark("engine: window + objects constructed");
        loading_ = &addService<LoadingService>();
        loading_->enter(LoadingService::Phase::Starting, "Starting the engine");
        loading_->setAssets([this] { return assetManager_.loading(); });
        assetService_ = &addService<AssetService>(assetManager_, AssetService::Hooks{
            .request = [this](std::string_view id) { return requestAsset(id, true); },
            .unload = [this](std::string_view id) { return unloadAsset(id); },
            .residentBytes = [] { return processResidentBytes(); },
        });
        assetService_->Warning.connect([this](const std::string &message) { reportDiagnostic(message, LogLevel::Warning); });
        auto camera = std::make_unique<CameraInstance>();
        camera->setLocalPFrame({
            .position = {0.0f, 3.2f, 8.0f},
            .rotation = glm::quatLookAtRH(
                glm::normalize(glm::vec3{0.0f, -0.12f, -1.0f}),
                glm::vec3{0.0f, 1.0f, 0.0f}),
        });
        defaultCamera_ = camera.get();
        defaultCameraDestroyingConnection_ = camera->Destroying.connect([this](Instance *) {
            defaultCamera_ = nullptr;
        });
        world_.addChild(std::move(camera));

        auto observer = std::make_unique<ObserverInstance>();
        observer_ = observer.get();
        observer_->setCurrentCamera(defaultCamera_);
        world_.addChild(std::move(observer));

        // With a renderer the liquid is stepped and drawn by it; when no
        // frame is drawn (a host stepping without drawing), stepped here.
        if (visualEngine_)
            fluids_.setRenderer([this](const ::york::fluid::LiquidFrame &frame) {
                std::scoped_lock lock(gpuMutex_);
                visualEngine_->stepLiquid(frame);
                return visualEngine_->takeLiquidResults();
            });
        // The surface layer's pools are finest round the camera.
        fluids_.setFocus([this]() -> std::optional<glm::vec3> {
            const CameraInstance *camera = observer_ != nullptr ? observer_->currentCamera() : nullptr;
            if (camera == nullptr || camera->isDestroyed()) return std::nullopt;
            return camera->worldPosition();
        });

        // A headless Engine (dedicated server) has no input, window or UI:
        // those globals are simply absent from Luau.
        if (inputDevice_) addService<InputService>(*inputDevice_);
        else if (offscreenInput_) addService<InputService>(*offscreenInput_);
        if (window_) addService<WindowService>(*window_);
        auto &audio = addService<AudioService>(world_, AudioConfig{
            .backend = (config.windowVisible && window_) ? config.audioBackend : AudioBackend::Null});
        audio.setTimeScaleProvider([this] { return simulation_.timeScale(); });
        audio.setListenerProvider([this]() -> const PositionalInstance * {
            return observer_ != nullptr ? observer_->currentCamera() : nullptr;
        });
        audio.setDiagnosticHandler([this](std::string_view message) {
            reportDiagnostic("audio: " + std::string{message}, LogLevel::Warning);
        });
        if (!config.fileSystemRoot.empty())
            addService<FileSystemService>(config.fileSystemRoot);
        netConfig_.role = config.netRole;
        netConfig_.port = config.netPort;
        netConfig_.playerName = config.playerName;
        netConfig_.maxPlayers = config.maxPlayers;
        netConfig_.streaming = config.netStreamRadius > 0 && config.netStreaming;
        netConfig_.streamEnter = config.netStreamRadius;
        netConfig_.streamExit = config.netStreamRadius * 1.2f;
        netConfig_.project = config.windowTitle;
        if (config.netRole == NetworkService::Role::Client) {
            const auto colon = config.netServer.rfind(':');
            const std::string host = config.netServer.substr(0, colon);
            const auto port = colon == std::string::npos ? net::kDefaultGamePort
                                                         : static_cast<std::uint16_t>(std::stoi(config.netServer.substr(colon + 1)));
            if (const auto endpoint = net::Endpoint::resolve(host.empty() ? "127.0.0.1" : host, port)) netConfig_.server = *endpoint;
            else throw std::invalid_argument("cannot resolve server address '" + config.netServer + "'");
        }
        if (!config.netPinKey.empty()) {
            const auto key = net::crypto::keyFromHex(config.netPinKey);
            if (!key) throw std::invalid_argument("--key must be 64 hexadecimal digits");
            netConfig_.pinnedServerKey = *key;
        }
        if (!config.netKeyFile.empty() && config.netRole != NetworkService::Role::Client) {
            std::filesystem::path file{config.netKeyFile};
            net::crypto::Key secret{};
            bool loaded = false;
            if (std::ifstream in{file, std::ios::binary}; in) {
                std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.pop_back();
                if (const auto key = net::crypto::keyFromHex(text)) { secret = *key; loaded = true; }
                else throw std::runtime_error("the server key file " + file.string() + " is not 64 hex digits");
            }
            if (!loaded) {
                net::crypto::randomBytes(secret);
                if (file.has_parent_path()) std::filesystem::create_directories(file.parent_path());
                std::ofstream out{file, std::ios::binary | std::ios::trunc};
                out << net::crypto::toHex(secret) << '\n';
                out.close();
                // The secret is the server's identity: only its owner may read it.
                std::filesystem::permissions(file, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                             std::filesystem::perm_options::replace);
            }
            netConfig_.serverSecret = secret;
        }
        network_ = &addService<NetworkService>(world_, [this] { return propertyContext(); }, [this](const Instance &instance) {
            return isEngineOwned(instance) || dynamic_cast<const ScreenGui *>(&instance) != nullptr ||
                   (network_ != nullptr && !network_->replicatesWorld()) ||   // a game that talks in packets only
                   (scripting_ != nullptr && scripting_->isClientMade(instance));   // local to this client: never replicated
        });
        network_->setLog(&debugLog_);
        network_->declareRole(config.netRole);
        if (config.netRole == NetworkService::Role::Client)
            network_->setViewpointProvider([this]() -> std::optional<glm::vec3> {
                const CameraInstance *camera = observer_ != nullptr ? observer_->currentCamera() : nullptr;
                if (camera == nullptr) return std::nullopt;
                return camera->worldPosition();
            });
        // Lays out every ScreenGui under the World; never touches the GPU.
        // Before the shell, which draws through it.
        if (!headless_)
            addService<UiService>(world_).setDecodedImages([this](std::string_view id) { return takePicture(id); });
        if (config.shellUi && !headless_) {
            auto &shell = addService<ShellService>(*getService<UiService>(), debugLog_, network_);
            shell.setQuitHandler([this] { requestQuit(); });
            // What the player is told when the link goes away or the server complains.
            network_->Disconnected.connect([&shell](std::string reason, bool kicked) {
                shell.showKick(kicked ? "You were kicked" : "Disconnected", reason.empty() ? "The connection to the server was lost." : reason);
            });
            network_->ConnectFailed.connect([&shell](std::string reason) { shell.showKick("Could not connect", reason); });
            network_->Failure.connect([&shell](std::string message) { shell.showError(message); });
        }
        if (const auto shaders = config.shaderDirectory.empty() ? defaultShaderDirectory() : config.shaderDirectory;
            !shaders.empty() && visualEngine_)
            visualEngine_->setShaderDirectory(shaders);
        // The player's graphics choices live in the GraphicsService (scripts
        // reach it as game.Graphics). A config naming a preset starts from it;
        // otherwise the legacy knobs seed it, with anti-aliasing off so the
        // editor and headless tools keep their exact pixels.
        headlessTickRate_ = config.headlessTickRate;
        graphics_ = &addService<GraphicsService>();
        graphics_->setCaptureHandler([this](const CameraInstance *camera, const std::uint32_t width,
                                            const std::uint32_t height, const bool includeUi) {
            return scriptCapture(camera, width, height, includeUi);
        });
        graphics_->setCaptureDirectory(config.fileSystemRoot);
        // YORK_GRAPHICS=Low|Medium|High|Ultra|Auto overrides the host's choice.
        const char *forcedPreset = std::getenv("YORK_GRAPHICS");
        const std::string startPreset = forcedPreset != nullptr && *forcedPreset != '\0' && !config.graphicsPreset.empty()
            ? forcedPreset : config.graphicsPreset;
        autoGraphics_ = startPreset == "Auto" || startPreset == "auto";
        if (!startPreset.empty() && graphics_->applyPreset(startPreset)) {
            // a named preset wins
        } else {
            GraphicsSettings seed = graphics_->settings();
            seed.antiAliasing = render::AntiAliasing::None;
            seed.renderScale = config.renderScale;
            seed.shadowResolution = config.shadowMapSize;
            seed.foliageDetail = config.foliageLodScale;
            seed.terrainDetail = config.terrainDetailScale;
            const bool lightPost = config.lightPostEffects && std::getenv("YORK_FULL_POST") == nullptr;
            seed.motionBlur = !lightPost;
            seed.depthOfField = true;
            seed.bloom = seed.ambientOcclusion = seed.reflections = seed.sunRays = true;
            graphics_->setSettings(seed);
        }
        // Applied now (before initialize(): the depth buffer and HDR targets
        // are built at the scene resolution) and again whenever a script or
        // the editor changes them.
        applyGraphicsChanges();
        // Global foliage LOD scale (pulls tree LODs/billboards in). Read before
        // the first build; YORK_FOLIAGE_SCALE can override it.
        bindScripting();
        const char *gpuSkin = std::getenv("YORK_GPU_SKIN");
        MeshPartInstance::setGpuSkinning(visualEngine_ != nullptr && !(gpuSkin != nullptr && gpuSkin[0] == '0'));

        // Give the simulation a sensible worker count out of the box; hosts
        // (york-player) and tests may still override it after construction.
        physics::SimulationSettings simulationSettings = simulation_.settings();
        simulationSettings.workerCount = defaultPhysicsWorkerCount();
        simulation_.setSettings(simulationSettings);
        platform::boot::mark("engine: services + scripting bound");
    }

    void Engine::detectGraphicsPreset() {
        if (!autoGraphics_ || graphics_ == nullptr || !visualEngine_)
            return;
        const render::GpuRating rating = machineRating(*visualEngine_);
        double pixels = 1280.0 * 720.0;
        int refresh = 0;
        if (window_) {
            // A game's window starts small and is then made to fill the screen.
            const GLFWvidmode *mode = glfwGetVideoMode(glfwGetPrimaryMonitor());
            const auto [width, height] = window_->framebufferSize();
            refresh = mode != nullptr ? mode->refreshRate : 0;
            pixels = std::max(static_cast<double>(width) * height,
                              mode != nullptr ? static_cast<double>(mode->width) * mode->height : 0.0);
        }
        const GraphicsService::Pick pick = GraphicsService::presetFor(rating, pixels, refresh);
        graphics_->setDetectedPreset(pick);
        // Unless something already chose.
        if (graphics_->settings() == *GraphicsService::presetSettings("High"))
            graphics_->applyPreset("Auto");
        std::cerr << "[graphics] " << rating.device << ": " << rating.passMs << " ms rating, preset " << pick.preset << ", up to "
                  << (pick.pixelBudget > 0.0f ? pick.pixelBudget : pixels * 1.0e-6) << " million pixels" << '\n';
        applyGraphicsChanges();
    }

    void Engine::applyGraphicsChanges() {
        if (graphics_ == nullptr || !visualEngine_)
            return;
        GraphicsSettings settings;
        const auto pixels = window_ ? window_->framebufferSize() : std::pair{0, 0};
        if (!graphics_->consumeChange(settings)) {
            // The automatic scale follows the window's size.
            if (pixels == scaledFor_)
                return;
            settings = graphics_->settings();
        }
        scaledFor_ = pixels;
        float renderScale = settings.renderScale;
        if (renderScale <= 0.0f) {
            // Auto: as many pixels as the window has, up to the budget; the
            // picture is scaled up from there. A 720p window never is.
            const float count = static_cast<float>(pixels.first) * static_cast<float>(pixels.second) * 1.0e-6f;
            renderScale = window_ && settings.pixelBudget > 0.0f && count > settings.pixelBudget
                ? std::max(std::sqrt(settings.pixelBudget / count), 0.25f) : 1.0f;
        }
        // YORK_RENDER_SCALE, YORK_SHADOW_SIZE, YORK_FOLIAGE_SCALE and
        // YORK_TERRAIN_DETAIL still override these inside the renderer.
        visualEngine_->setRenderScale(renderScale);
        if (std::getenv("YORK_FRAME_TIMING"))
            std::cerr << "[frame] graphics preset " << settings.preset << " render scale " << visualEngine_->renderScale() << '\n';
        visualEngine_->setShadowMapSize(settings.shadowResolution);
        visualEngine_->setLite(!settings.softShadows);
        visualEngine_->setLampShadowSize(settings.lampShadowResolution);
        visualEngine_->setLodPixelError(1.5f / std::max(settings.modelDetail, 0.1f));
        landscape_.setFoliageLodScale(settings.foliageDetail);
        landscape_.setTerrainDetailScale(settings.terrainDetail);
    }

    void Engine::bindScripting() {
        // The camera and script services are created after the VM because Engine
        // owns the camera. Publishing them here keeps the Luau globals stable
        // for the whole VM lifetime.
        if (!moduleRoot_.empty()) scripting_->setModuleRoot(moduleRoot_);
        if (auto *input = getService<InputService>()) scripting_->setInput(*input);
        if (auto *windowService = getService<WindowService>()) scripting_->setWindowService(*windowService);
        if (auto *fileSystem = getService<FileSystemService>()) scripting_->setFileSystem(*fileSystem);
        if (auto *audio = getService<AudioService>()) scripting_->setAudio(*audio);
        if (auto *ui = getService<UiService>()) scripting_->setUi(*ui);
        if (graphics_ != nullptr) scripting_->setGraphics(*graphics_);
        if (loading_ != nullptr) scripting_->setLoading(*loading_);
        if (assetService_ != nullptr) scripting_->setAssets(*assetService_);
        if (auto *shell = getService<ShellService>()) scripting_->setShell(*shell);
        if (network_ != nullptr) {
            scripting_->setNetwork(*network_);
            // Each process only runs the scripts of the halves it has.
            scripting_->setActiveContexts(netConfig_.role == NetworkService::Role::Server ? RunContextMask::ServerBuild
                                          : netConfig_.role == NetworkService::Role::Client ? RunContextMask::ClientBuild
                                          : RunContextMask::Local);
        }
        if (defaultCamera_ != nullptr) scripting_->setCamera(*defaultCamera_);
        scripting_->setPrintHandler([this](std::string_view line) {
            debugLog_.add(LogLevel::Output, line);
            if (printHandler_) printHandler_(line);
            else { std::fwrite(line.data(), 1, line.size(), stdout); std::fputc('\n', stdout); }
        });
        scripting_->setWarnHandler([this](std::string_view line) { reportDiagnostic(line, LogLevel::Warning); });
        scripting_->setSceneLoader([this](std::string_view name) { requestScene(name); });
        scripting_->setAnimationClips([this](std::string_view key) { return animationClip(key); });
        scripting_->setMotionDatabases([this](std::string_view assetId) { return motionDatabase(assetId); });
        scripting_->setWoundSheets([this](std::string_view filter, std::string_view flesh) { return woundSheet(filter, flesh); });
        scripting_->setPropertyContext(propertyContext());
    }

    void Engine::resetScripting() {
        pendingScene_.reset();
        if (loading_) loading_->endScene(false);
        // The old VM disconnects its callbacks while the World still exists.
        scripting_.reset();
        // Sound the script left running ends with it; assets are read afresh.
        if (auto *audio = getService<AudioService>()) {
            audio->stopAll();
            audio->forgetAssets();
        }
        scripting_ = std::make_unique<LuauRuntime>(world_, simulation_);
        bindScripting();
    }

    void Engine::configureProject(std::filesystem::path moduleRoot, std::filesystem::path fileSystemRoot) {
        pendingScene_.reset();
        if (loading_) loading_->endScene(false);
        sceneProject_.reset();
        // The VM holds pointers to the FileSystem service; drop it first.
        scripting_.reset();
        std::erase_if(services_, [](const std::unique_ptr<Service> &service) {
            return dynamic_cast<FileSystemService *>(service.get()) != nullptr;
        });
        if (graphics_ != nullptr) graphics_->setCaptureDirectory(fileSystemRoot);
        if (!fileSystemRoot.empty())
            addService<FileSystemService>(std::move(fileSystemRoot));
        moduleRoot_ = std::move(moduleRoot);
        clearWorld();
        if (auto *audio = getService<AudioService>()) {
            audio->stopAll();
            audio->forgetAssets();
        }
        // Meshes belong to the previous project's assets.
        meshAssets_.clear();
        landscape_.forgetModels();
        clipAssets_.clear();
        scripting_ = std::make_unique<LuauRuntime>(world_, simulation_);
        bindScripting();
    }

    void Engine::clearWorld() {
        for (Instance *child : world_.children())
            if (!isEngineOwned(*child))
                child->destroy();
    }

    std::vector<std::string> Engine::loadScene(const std::filesystem::path &file) {
        initialize();
        const reflection::PropertyContext context = propertyContext();
        auto parsed = scene::parse(scene::readFile(file), context);
        std::vector<std::string> warnings = std::move(parsed.warnings);
        scene::replaceWorldContent(world_, std::move(parsed), context,
                                   [this](const Instance &instance) { return isEngineOwned(instance); });
        return warnings;
    }

    void Engine::setSceneProject(Project project) {
        pendingScene_.reset();
        if (loading_) loading_->endScene(false);
        sceneProject_ = std::move(project);
    }

    void Engine::requestScene(std::string_view name) {
        if (name.empty() || !std::all_of(name.begin(), name.end(), [](unsigned char c) {
                return std::isalnum(c) || c == ' ' || c == '_' || c == '-';
            }))
            throw std::invalid_argument("scene name must use letters, digits, spaces, - or _");
        std::string bytes;
        if (pack_) {
            auto entry = pack_->read(std::string{pack::kScenePrefix} + std::string{name});
            if (!entry) throw std::runtime_error("scene not found: " + std::string{name});
            bytes = std::move(*entry);
        } else if (sceneProject_) {
            const auto directory = sceneProject_->resolve("scenes");
            const auto file = sceneProject_->resolve(std::filesystem::path{"scenes"} /
                                                      (std::string{name} + std::string{scene::kExtension}));
            if (file.parent_path() != directory || !std::filesystem::is_regular_file(file))
                throw std::runtime_error("scene not found: " + std::string{name});
            bytes = scene::readFile(file);
        } else {
            throw std::runtime_error("no project scenes are available");
        }
        // Start the scene's assets now and swap once they are in, so parsing finds them cached
        // and the old scene (or the game's loading screen) keeps running meanwhile.
        pendingSceneAssets_.clear();
        if (asyncAssets()) {
            std::set<std::string, std::less<>> ids;
            collectAssetIds(bytes, ids);
            for (const std::string &id : ids)
                if (requestAsset(id))
                    pendingSceneAssets_.push_back(id);
        }
        loading_->beginScene(std::string{name});
        pendingScene_ = std::make_pair(std::string{name}, std::move(bytes));
    }

    void Engine::applyRequestedScene() {
        if (!pendingScene_) return;
        std::size_t arrived = 0;
        for (const std::string &id : pendingSceneAssets_)
            if (const AssetState state = assetManager_.state(id);
                state != AssetState::Queued && state != AssetState::Decoding && state != AssetState::Decoded)
                ++arrived;
        loading_->sceneAssets(arrived, pendingSceneAssets_.size());
        if (arrived < pendingSceneAssets_.size())
            return;   // still arriving; the swap waits
        pendingSceneAssets_.clear();
        auto request = std::move(*pendingScene_);
        pendingScene_.reset();
        try {
            const auto context = propertyContext();
            auto parsed = scene::parse(request.second, context);
            for (const auto &warning : parsed.warnings) {
                const std::string message = "scene " + request.first + ": " + warning;
                reportDiagnostic(message, LogLevel::Warning);
            }
            // The editor must discard selection even if a listener throws while
            // the old World is being replaced.
            ++sceneRevision_;
            scene::replaceWorldContent(world_, std::move(parsed), context,
                                       [this](const Instance &instance) { return isEngineOwned(instance); });
            loading_->endScene(true);
        } catch (const std::exception &error) {
            loading_->endScene(false);
            const std::string message = "cannot load scene " + request.first + ": " + error.what();
            reportDiagnostic(message);
        }
    }

    std::string Engine::startProject(const Project &project, const StartOptions options) {
        initialize();
        setSceneProject(project);
        ensureProjectAssets(project);
        platform::boot::mark("project: begin startup scene");
        if (project.startupScene && options.loadScene)
            for (const std::string &warning : loadScene(project.resolve(*project.startupScene)))
                std::cerr << "scene: " << warning << '\n';
        platform::boot::mark("project: startup scene loaded");
        scripting_->setStrictNet(project.strictNet);
        if (!options.runEntryScript)
            return beginNetwork();
        const std::string source = ProjectManager::readEntryScript(project);
        const std::filesystem::path sourceRoot = project.resolve("src");
        const std::filesystem::path entry = project.resolve(project.entryScript);
        const std::string name = entry.lexically_relative(sourceRoot).generic_string();
        std::string failure = scripting_->execute(source, name.empty() || name.starts_with("..")
                                                              ? project.entryScript.generic_string() : name);
        platform::boot::mark("project: entry script ran");
        if (failure.empty())
            loading_->enter(LoadingService::Phase::Ready, "Ready");
        return failure.empty() ? beginNetwork() : failure;
    }

    int parseNetworkFlag(EngineConfig &config, const int argc, char **argv, const int i) {
        const std::string_view flag{argv[i]};
        const auto isNumber = [](const char *text) { return text != nullptr && *text != '\0' && std::all_of(text, text + std::strlen(text), [](const unsigned char c) { return std::isdigit(c); }); };
        if (flag == "--host") {
            config.netRole = NetworkService::Role::Host;
            if (i + 1 < argc && isNumber(argv[i + 1])) { config.netPort = static_cast<std::uint16_t>(std::stoi(argv[i + 1])); return 2; }
            return 1;
        }
        if (flag == "--dedicated") { config.netRole = NetworkService::Role::Server; return 1; }
        if (flag == "--join" && i + 1 < argc) { config.netRole = NetworkService::Role::Client; config.netServer = argv[i + 1]; return 2; }
        if (flag == "--key" && i + 1 < argc) { config.netPinKey = argv[i + 1]; return 2; }
        if (flag == "--keyfile" && i + 1 < argc) { config.netKeyFile = argv[i + 1]; return 2; }
        if (flag == "--name" && i + 1 < argc) { config.playerName = argv[i + 1]; return 2; }
        if (flag == "--port" && i + 1 < argc && isNumber(argv[i + 1])) { config.netPort = static_cast<std::uint16_t>(std::stoi(argv[i + 1])); return 2; }
        return 0;
    }

    void Engine::reportDiagnostic(const std::string_view message, const LogLevel level) {
        debugLog_.add(level, message);
        if (leveledDiagnosticHandler_) leveledDiagnosticHandler_(message, level);
        else if (diagnosticHandler_) diagnosticHandler_(message);
        else std::cerr << message << '\n';
    }

    namespace {
        std::mutex defaultShaderMutex;
        std::filesystem::path defaultShaders;
    }

    void setDefaultShaderDirectory(std::filesystem::path directory) {
        const std::scoped_lock lock{defaultShaderMutex};
        defaultShaders = std::move(directory);
    }

    std::filesystem::path defaultShaderDirectory() {
        const std::scoped_lock lock{defaultShaderMutex};
        return defaultShaders;
    }

    double Engine::clockNow() const {
        if (clock_) return clock_();
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // Starts the network once the entry script has declared its packets.
    std::string Engine::beginNetwork() {
        if (network_ == nullptr || network_->running()) return {};
        const auto result = network_->start(netConfig_, clockNow());
        if (result.ok)
            if (const std::string key = network_->serverKeyHex(); !key.empty()) {
                // What a client passes as --key to be sure it is talking to this server.
                debugLog_.add(LogLevel::Network, "server key: " + key);
                if (headless_) std::cout << "server key: " << key << std::endl;
            }
        return result.ok ? std::string{} : "network: " + result.error;
    }

    void Engine::setDiagnosticHandler(std::function<void(std::string_view)> handler) {
        diagnosticHandler_ = std::move(handler);
    }

    void Engine::setPrintHandler(std::function<void(std::string_view)> handler) {
        printHandler_ = std::move(handler);
    }

    bool Engine::isEngineOwned(const Instance &instance) const noexcept {
        if (const auto *screen = dynamic_cast<const ScreenGui *>(&instance); screen != nullptr && !screen->resetOnLoad())
            return true;   // a game's loading screen outlives the scene change it covers
        return &instance == observer_ || &instance == defaultCamera_ || landscape_.owns(instance);
    }

    reflection::PropertyContext Engine::propertyContext() {
        // These resolve lazily, uploading a mesh to the GPU on first use. A
        // script setting MeshAsset runs on the sim worker in the overlapped
        // loop, so the upload is serialised against renderFrame on the main
        // thread; the lock is uncontended on the main thread.
        // A loaded asset answers from the cache without the GPU lock. An unloaded one is either
        // waited for (the default: nothing changes for the editor, tests and servers) or, while
        // async assets are on, queued and answered "nothing yet" so the script never stalls.
        return {
            .simulation = &simulation_,
            .resolveMesh = [this](std::string_view assetKey) -> std::optional<render::MeshId> {
                if (const CachedLookup hit = lookupCached(assetKey); hit.found)
                    return hit.mesh;
                if (asyncAssets()) {
                    std::string_view id;
                    std::size_t index = 0;
                    if (splitAssetKey(assetKey, id, index)) requestAsset(id);
                    return std::nullopt;
                }
                std::scoped_lock lock(gpuMutex_);
                return meshForAsset(assetKey);
            },
            .resolveSkin = [this](std::string_view assetKey) -> std::shared_ptr<const SkinnedMeshSource> {
                if (const CachedLookup hit = lookupCached(assetKey); hit.found)
                    return hit.skin;
                if (asyncAssets())
                    return nullptr;
                std::scoped_lock lock(gpuMutex_);
                return skinForAsset(assetKey);
            },
            .resolveMeshBounds = [this](std::string_view assetKey) -> std::optional<LocalBounds> {
                if (const CachedLookup hit = lookupCached(assetKey); hit.found)
                    return hit.bounds;
                if (asyncAssets())
                    return std::nullopt;
                std::scoped_lock lock(gpuMutex_);
                return meshBoundsForAsset(assetKey);
            },
        };
    }

    void Engine::setAssetLocator(AssetLocator locator) {
        assetLocator_ = std::move(locator);
        if (auto *audio = getService<AudioService>())
            audio->setAssetProvider(audio::fileProvider(assetLocator_));
        if (auto *ui = getService<UiService>()) {
            // Fonts, images and stylesheets: an unreadable file is a missing asset.
            ui->setAssetProvider([read = audio::fileProvider(assetLocator_)](std::string_view assetId)
                                     -> std::optional<std::string> {
                try {
                    return read(assetId);
                } catch (const std::exception &) {
                    return std::nullopt;
                }
            });
        }
    }

    void Engine::setCookedMeshProvider(std::function<std::optional<std::string>(std::string_view)> provider) {
        cookedMeshProvider_ = std::move(provider);
    }

    void Engine::setPack(std::shared_ptr<const pack::GamePack> pack) {
        if (initialized_)
            throw std::logic_error("the game pack must be set before the Engine is initialized");
        pack_ = std::move(pack);
        if (const auto names = pack_->read(pack::kNamesEntry)) {
            std::istringstream lines{*names};
            for (std::string line; std::getline(lines, line);)
                if (const auto tab = line.find('\t'); tab != std::string::npos)
                    packedNames_.emplace(line.substr(0, tab), line.substr(tab + 1));
        }
        // Packed players enqueue assets before engine initialization. Install
        // the immutable provider before publishing any decode jobs.
        setCookedMeshProvider([pack = pack_](std::string_view id) -> std::optional<std::string> {
            return pack->read(std::string{pack::kMeshPrefix} + std::string{id});
        });
        if (auto *audio = getService<AudioService>())
            audio->setAssetProvider(audio::packProvider(pack_));
        if (auto *ui = getService<UiService>())
            ui->setAssetProvider([pack = pack_](std::string_view assetId) -> std::optional<std::string> {
                // As with loose files: an unreadable one is a missing asset.
                try {
                    if (auto bytes = pack->read(std::string{pack::kImagePrefix} + std::string{assetId}))
                        return bytes;
                    return pack->read(std::string{pack::kFontPrefix} + std::string{assetId});
                } catch (const std::exception &) {
                    return std::nullopt;
                }
            });
        if (visualEngine_) visualEngine_->setShaderProvider([pack = pack_](std::string_view name) -> std::optional<std::vector<uint32_t>> {
            const auto words = pack->read(std::string{pack::kShaderPrefix} + std::string{name});
            if (!words)
                return std::nullopt;
            std::vector<uint32_t> spirv(words->size() / sizeof(uint32_t));
            std::memcpy(spirv.data(), words->data(), spirv.size() * sizeof(uint32_t));
            return spirv;
        });
    }

    std::string Engine::startPackedGame() {
        initialize();
        if (!pack_)
            return "no game data is loaded";
        const auto metaBytes = pack_->read(pack::kMetaEntry);
        if (!metaBytes)
            return "the game data has no manifest";
        const pack::GameMeta meta = pack::decodeMeta(*metaBytes);

        auto pack = pack_;
        scripting_->setBytecodeProvider([pack](std::string_view module) -> std::optional<std::string> {
            return pack->read(std::string{pack::kLuauPrefix} + std::string{module});
        });

        if (!meta.startupScene.empty()) {
            const auto sceneBytes = pack_->read(meta.startupScene);
            if (!sceneBytes)
                return "the startup scene is missing from the game data";
            const reflection::PropertyContext context = propertyContext();
            auto parsed = scene::parse(*sceneBytes, context);
            scene::replaceWorldContent(world_, std::move(parsed), context,
                                       [this](const Instance &instance) { return isEngineOwned(instance); });
        }
        platform::boot::mark("pack: startup scene loaded");
        const auto entry = pack_->read(std::string{pack::kLuauPrefix} + meta.entryModule);
        if (!entry)
            return "the entry script is missing from the game data";
        scripting_->setStrictNet(meta.strictNet);
        std::string failure = scripting_->executeBytecode(*entry, meta.entryModule);
        platform::boot::mark("pack: entry script ran");
        if (failure.empty())
            loading_->enter(LoadingService::Phase::Ready, "Ready");
        return failure.empty() ? beginNetwork() : failure;
    }

    std::optional<types::VisualAssetBundle> Engine::loadBundle(const std::string_view assetId) {
        if (assetId == "builtin:birch" || assetId == "builtin:small-tree")
            return loadBuiltinTree(assetId);
        if (cookedMeshProvider_) {
            const auto cooked = cookedMeshProvider_(assetId);
            if (!cooked)
                return std::nullopt;
            return pack::readBundle(*cooked);
        }
        if (!assetLocator_)
            return std::nullopt;
        const auto source = assetLocator_(assetId);
        if (!source)
            return std::nullopt;
        return decodeBundleFile(*source);
    }

    std::vector<std::shared_ptr<const SkinnedMeshSource>> Engine::skinsOf(const types::VisualAssetBundle &bundle) {
        std::vector<std::shared_ptr<const Skeleton>> skeletons;
        skeletons.reserve(bundle.skins.size());
        for (const types::SkinData &skin : bundle.skins)
            skeletons.push_back(std::make_shared<const Skeleton>(skin));
        // glTF puts the skin on the node, not the mesh: a mesh takes the skin
        // of the first node that draws it skinned.
        std::vector<std::shared_ptr<const SkinnedMeshSource>> result(bundle.meshes.size());
        for (const types::SceneObjectData &object : bundle.objects) {
            if (!object.skinIndex || object.meshIndex >= bundle.meshes.size() || result[object.meshIndex])
                continue;
            const types::MeshData &mesh = bundle.meshes[object.meshIndex];
            if (mesh.skin.empty() || *object.skinIndex >= skeletons.size())
                continue;
            auto source = std::make_shared<SkinnedMeshSource>();
            source->skeleton = skeletons[*object.skinIndex];
            source->vertices = mesh.vertices;
            source->influences = mesh.skin;
            source->indices = mesh.indices;
            source->primitives = mesh.primitives;
            if (!mesh.morphs.empty())
                source->morphs = std::make_shared<const std::vector<types::MorphTargetData>>(mesh.morphs);
            result[object.meshIndex] = std::move(source);
        }
        return result;
    }

    const Engine::ImportedModel *Engine::importedModel(const std::string_view assetId, const bool instanced) {
        {
            const std::scoped_lock cache{assetCacheMutex_};
            if (const auto found = meshAssets_.find(assetId); found != meshAssets_.end())
                return &found->second;
        }
        if (!initialized_)
            return nullptr;
        // Already decoded on the asset threads: only the upload is left.
        std::shared_ptr<types::VisualAssetBundle> bundle = takePrepared(assetId);
        if (!bundle) {
            auto loaded = loadBundle(assetId);
            if (!loaded)
                return nullptr;
            bundle = std::make_shared<types::VisualAssetBundle>(std::move(*loaded));
        }
        ImportedModel model;
        model.skins = skinsOf(*bundle);
        for (const types::MeshData &mesh : bundle->meshes) {
            LocalBounds bounds{glm::vec3{0.0f}, glm::vec3{0.0f}};
            if (!mesh.vertices.empty()) {
                bounds = {mesh.vertices.front().position, mesh.vertices.front().position};
                for (const types::Vertex &vertex : mesh.vertices) {
                    bounds.min = glm::min(bounds.min, vertex.position);
                    bounds.max = glm::max(bounds.max, vertex.position);
                }
            }
            model.bounds.push_back(bounds);
        }
        // Forest batches always draw the authored mesh for their band.
        // Avoid simplifying every variant and every band on the first frame.
        if (instanced)
            for (auto &mesh : bundle->meshes) { mesh.generateLods = false; mesh.lodBuild.reset(); }
        model.instanced = instanced;
        model.gpu = uploadVisual(*bundle);
        model.meshes = model.gpu.meshes;
        model.objects = bundle->objects;
        model.skins.resize(model.meshes.size());
        model.memory.gpuBytes = bundleGpuBytes(*bundle);
        for (const auto &skin : model.skins)
            if (skin)
                model.memory.cpuBytes += skin->vertices.size() * sizeof(types::Vertex) +
                                         skin->influences.size() * sizeof(types::SkinVertex) +
                                         skin->indices.size() * sizeof(std::uint32_t);
        // The same import also feeds the clip cache, so a character file is
        // read once for its mesh and its animations.
        std::vector<std::shared_ptr<const AnimationClip>> clips;
        for (types::AnimationClipData &clip : bundle->animations)
            clips.push_back(std::make_shared<const AnimationClip>(std::move(clip)));
        const std::string key{assetId};
        const ImportedModel *result = nullptr;
        {
            const std::scoped_lock cache{assetCacheMutex_};
            if (!clipAssets_.contains(assetId))
                clipAssets_.emplace(key, std::move(clips));
            result = &meshAssets_.emplace(key, std::move(model)).first->second;
        }
        // A blocking load is listed with the rest (a decode in flight records its own).
        assetManager_.adopt(key, AssetKind::Model, result->memory);
        return result;
    }

    const std::vector<std::shared_ptr<const AnimationClip>> *Engine::importedClips(const std::string_view assetId) {
        {
            const std::scoped_lock cache{assetCacheMutex_};
            if (const auto found = clipAssets_.find(assetId); found != clipAssets_.end())
                return &found->second;
        }
        // Kept: the model upload that follows a prefetch still needs its bundle.
        std::shared_ptr<types::VisualAssetBundle> bundle = takePrepared(assetId, true);
        if (!bundle) {
            auto loaded = loadBundle(assetId);
            if (!loaded)
                return nullptr;
            bundle = std::make_shared<types::VisualAssetBundle>(std::move(*loaded));
        }
        std::vector<std::shared_ptr<const AnimationClip>> clips;
        clips.reserve(bundle->animations.size());
        // Copies when the bundle is still wanted for its meshes; a private one is moved from.
        const bool shared = bundle.use_count() > 1;
        for (types::AnimationClipData &clip : bundle->animations)
            clips.push_back(shared ? std::make_shared<const AnimationClip>(types::AnimationClipData{clip})
                                   : std::make_shared<const AnimationClip>(std::move(clip)));
        const std::scoped_lock cache{assetCacheMutex_};
        return &clipAssets_.emplace(std::string{assetId}, std::move(clips)).first->second;
    }

    std::shared_ptr<const AnimationClip> Engine::animationClip(const std::string_view key) {
        std::string_view assetId = key;
        std::string_view selector;
        if (const auto hash = key.find('#'); hash != std::string_view::npos) {
            assetId = key.substr(0, hash);
            selector = key.substr(hash + 1);
        }
        try {
            const auto *clips = importedClips(assetId);
            if (clips == nullptr || clips->empty())
                return nullptr;
            if (selector.empty())
                return clips->front();
            for (const auto &clip : *clips)
                if (clip->name() == selector)
                    return clip;
            // Not a name: a clip index, for files with unnamed animations.
            std::size_t index = 0;
            for (const char digit : selector) {
                if (digit < '0' || digit > '9')
                    return nullptr;
                index = index * 10 + static_cast<std::size_t>(digit - '0');
            }
            return index < clips->size() ? (*clips)[index] : nullptr;
        } catch (const std::exception &error) {
            reportDiagnostic("cannot load animation asset " + std::string{assetId} + ": " + error.what());
            return nullptr;
        }
    }

    std::shared_ptr<const render::WoundSheet> Engine::woundSheet(const std::string_view filter, const std::string_view flesh) {
        const std::pair key{std::string{filter}, std::string{flesh}};
        if (const auto found = woundSheets_.find(key); found != woundSheets_.end())
            return found->second;
        const auto image = [this](const std::string &assetId) {
            if (const auto ready = takePicture(assetId))
                return std::move(*ready);
            std::string bytes;
            if (pack_) {
                auto data = pack_->read(std::string{pack::kImagePrefix} + assetId);
                if (!data)
                    throw std::runtime_error("no image asset '" + assetId + "'");
                bytes = std::move(*data);
            } else {
                const auto read = audio::fileProvider(assetLocator_)(assetId);
                if (!read)
                    throw std::runtime_error("no image asset '" + assetId + "'");
                bytes = *read;
            }
            return assets::decodeImage(assetId, {}, std::vector<std::uint8_t>{bytes.begin(), bytes.end()});
        };
        auto sheet = std::make_shared<const render::WoundSheet>(render::WoundSheet{image(key.first), image(key.second)});
        woundSheets_.emplace(key, sheet);
        return sheet;
    }

    std::shared_ptr<const MotionDatabase> Engine::motionDatabase(const std::string_view assetId) {
        {
            const std::scoped_lock cache{assetCacheMutex_};
            if (const auto found = motionDatabases_.find(assetId); found != motionDatabases_.end())
                return found->second;
        }
        if (assetManager_.state(assetId) == AssetState::Queued || assetManager_.state(assetId) == AssetState::Decoding) {
            assetManager_.waitDecoded(assetId);
            const std::scoped_lock cache{assetCacheMutex_};
            if (const auto found = motionDatabases_.find(assetId); found != motionDatabases_.end())
                return found->second;
        }
        std::optional<std::string> bytes;
        if (pack_) {
            bytes = pack_->read(std::string{pack::kMotionPrefix} + std::string{assetId});
        } else if (assetLocator_) {
            if (const auto source = assetLocator_(assetId); source && source->extension() == ".yorkmotion") {
                std::ifstream file{*source, std::ios::binary};
                if (!file)
                    throw std::runtime_error("cannot read motion database: " + source->generic_string());
                bytes = std::string{std::istreambuf_iterator<char>{file}, {}};
            }
        }
        if (!bytes)
            return nullptr;
        auto database = std::make_shared<const MotionDatabase>(MotionDatabase::parse(*bytes));
        const std::scoped_lock cache{assetCacheMutex_};
        motionDatabases_.emplace(std::string{assetId}, database);
        return database;
    }

    void Engine::forgetMotionDatabase(const std::string_view assetId) {
        const std::scoped_lock cache{assetCacheMutex_};
        motionDatabases_.erase(std::string{assetId});
    }

    std::vector<std::string> Engine::animationClipNames(const std::string_view assetId) {
        std::vector<std::string> names;
        try {
            if (const auto *clips = importedClips(assetId))
                for (const auto &clip : *clips)
                    names.push_back(clip->name());
        } catch (const std::exception &) {
        }
        return names;
    }

    std::optional<LocalBounds> Engine::meshBoundsForAsset(const std::string_view assetKey) {
        std::string_view assetId = assetKey;
        std::size_t index = 0;
        if (const auto hash = assetKey.find('#'); hash != std::string_view::npos) {
            assetId = assetKey.substr(0, hash);
            for (const char digit : assetKey.substr(hash + 1)) {
                if (digit < '0' || digit > '9')
                    return std::nullopt;
                index = index * 10 + static_cast<std::size_t>(digit - '0');
            }
        }
        try {
            const auto *model = importedModel(assetId);
            if (model == nullptr || index >= model->bounds.size())
                return std::nullopt;
            return model->bounds[index];
        } catch (const std::exception &) {
            return std::nullopt;
        }
    }

    std::shared_ptr<const SkinnedMeshSource> Engine::skinForAsset(const std::string_view assetKey) {
        std::string_view assetId = assetKey;
        std::size_t index = 0;
        if (const auto hash = assetKey.find('#'); hash != std::string_view::npos) {
            assetId = assetKey.substr(0, hash);
            for (const char digit : assetKey.substr(hash + 1)) {
                if (digit < '0' || digit > '9')
                    return nullptr;
                index = index * 10 + static_cast<std::size_t>(digit - '0');
            }
        }
        try {
            const auto *model = importedModel(assetId);
            if (model == nullptr || index >= model->skins.size())
                return nullptr;
            return model->skins[index];
        } catch (const std::exception &) {
            // meshForAsset reports the same failure; one message is enough.
            return nullptr;
        }
    }

    std::optional<render::MeshId> Engine::meshForAsset(const std::string_view assetKey) {
        std::string_view assetId = assetKey;
        std::size_t index = 0;
        if (const auto hash = assetKey.find('#'); hash != std::string_view::npos) {
            assetId = assetKey.substr(0, hash);
            const std::string_view suffix = assetKey.substr(hash + 1);
            index = 0;
            for (const char digit : suffix) {
                if (digit < '0' || digit > '9')
                    return std::nullopt;
                index = index * 10 + static_cast<std::size_t>(digit - '0');
            }
        }
        try {
            const auto *model = importedModel(assetId);
            if (model == nullptr || index >= model->meshes.size())
                return std::nullopt;
            return model->meshes[index];
        } catch (const std::exception &error) {
            // A broken source file must not take the scene down with it.
            reportDiagnostic("cannot load mesh asset " + std::string{assetId} + ": " + error.what());
            return std::nullopt;
        }
    }

    Engine::CachedLookup Engine::lookupCached(const std::string_view assetKey) const {
        std::string_view assetId;
        std::size_t index = 0;
        CachedLookup result;
        if (!splitAssetKey(assetKey, assetId, index))
            return result;
        const std::scoped_lock cache{assetCacheMutex_};
        const auto found = meshAssets_.find(assetId);
        if (found == meshAssets_.end())
            return result;
        result.found = true;
        const ImportedModel &model = found->second;
        if (index < model.meshes.size()) result.mesh = model.meshes[index];
        if (index < model.skins.size()) result.skin = model.skins[index];
        if (index < model.bounds.size()) result.bounds = model.bounds[index];
        return result;
    }

    std::shared_ptr<types::VisualAssetBundle> Engine::takePrepared(const std::string_view assetId, const bool keep) {
        // A decode already under way is worth waiting for: doing it again here would only be slower.
        if (const AssetState state = assetManager_.state(assetId);
            state == AssetState::Queued || state == AssetState::Decoding)
            assetManager_.waitDecoded(assetId);
        const std::scoped_lock lock{preparedMutex_};
        const auto found = prepared_.find(assetId);
        if (found == prepared_.end())
            return nullptr;
        auto bundle = found->second;
        if (!keep)
            prepared_.erase(found);
        return bundle;
    }

    std::shared_ptr<types::ImageData> Engine::takePicture(const std::string_view assetId) {
        const std::scoped_lock lock{preparedMutex_};
        const auto found = pictures_.find(assetId);
        if (found == pictures_.end())
            return nullptr;
        auto picture = std::move(found->second);
        pictures_.erase(found);
        return picture;
    }

    bool Engine::requestAsset(const std::string_view assetId, const bool pictures) {
        if (assetId.empty() || assetId.starts_with("builtin:"))
            return false;
        const std::string id{assetId};
        switch (assetManager_.state(id)) {
        case AssetState::Queued: case AssetState::Decoding: case AssetState::Decoded: case AssetState::Ready:
            return true;
        case AssetState::Failed:
            return false;   // reported once; asking again every frame would only repeat it
        case AssetState::Unloaded:
            break;
        }
        {
            const std::scoped_lock cache{assetCacheMutex_};
            if (const auto found = meshAssets_.find(assetId); found != meshAssets_.end()) {
                assetManager_.adopt(id, AssetKind::Model, found->second.memory);
                return true;
            }
            if (motionDatabases_.contains(assetId))
                return true;
        }

        AssetManager::Job job;
        job.id = id;
        // Where the bytes come from: the game pack, or a source file the project's database names.
        std::filesystem::path source;
        bool packedMotion = false;
        bool packedPicture = false;
        if (pack_) {
            // Its size only: reading it is the decode's, on a thread of its own.
            std::string entry = std::string{pack::kMotionPrefix} + id;
            if (pack_->contains(entry)) {
                packedMotion = true;
            } else if (entry = std::string{pack::kMeshPrefix} + id; !pack_->contains(entry)) {
                entry = std::string{pack::kImagePrefix} + id;
                if (!pictures || !pack_->contains(entry))
                    return false;
                packedPicture = true;
            }
            job.sourceBytes = pack_->size(entry);
            if (const auto name = packedNames_.find(id); name != packedNames_.end())
                job.name = name->second;
        } else {
            std::optional<std::filesystem::path> located;
            {
                const std::scoped_lock lock{locatorMutex_};
                if (assetLocator_)
                    located = assetLocator_(id);
            }
            if (!located)
                return false;
            source = *located;
            job.name = source.stem().string();
            std::error_code ignored;
            job.sourceBytes = std::filesystem::file_size(source, ignored);
        }

        if (packedPicture || (pictures && !pack_ && isPictureExtension(source.extension().string()))) {
            job.kind = AssetKind::Image;
            const auto *ui = getService<UiService>();
            if (ui == nullptr || ui->hasImage(id)) {
                // Nothing draws here, or it has been drawn.
                assetManager_.adopt(id, AssetKind::Image, {}, job.sourceBytes);
                return true;
            }
            job.decode = [this, id, source, packedPicture] {
                std::vector<std::uint8_t> bytes;
                if (packedPicture) {
                    const auto packed = pack_->read(std::string{pack::kImagePrefix} + id);
                    if (!packed)
                        throw std::runtime_error("cannot read image " + id);
                    bytes.assign(packed->begin(), packed->end());
                } else {
                    std::ifstream file{source, std::ios::binary};
                    if (!file)
                        throw std::runtime_error("cannot read image: " + source.generic_string());
                    bytes.assign(std::istreambuf_iterator<char>{file}, {});
                }
                auto picture = std::make_shared<types::ImageData>(assets::decodeImage(id, {}, bytes));
                const std::scoped_lock lock{preparedMutex_};
                pictures_[id] = std::move(picture);
            };
            job.finalize = [this, id]() -> AssetMemory {
                const std::scoped_lock lock{preparedMutex_};
                const auto found = pictures_.find(id);
                // What it takes once it is drawn.
                return {.gpuBytes = found != pictures_.end() ? found->second->rgbaPixels.size() : 0};
            };
        } else if (packedMotion || (!pack_ && source.extension() == ".yorkmotion")) {
            job.kind = AssetKind::Motion;
            job.decode = [this, id, source, packedMotion] {
                std::string bytes;
                if (packedMotion) {
                    bytes = pack_->read(std::string{pack::kMotionPrefix} + id).value_or(std::string{});
                    assetManager_.report(id, "Decoding", 0.5f);
                } else {
                    std::ifstream file{source, std::ios::binary};
                    if (!file)
                        throw std::runtime_error("cannot read motion database: " + source.generic_string());
                    bytes.assign(std::istreambuf_iterator<char>{file}, {});
                }
                auto database = std::make_shared<const MotionDatabase>(MotionDatabase::parse(bytes));
                const std::scoped_lock cache{assetCacheMutex_};
                motionDatabases_.emplace(id, std::move(database));
            };
            job.finalize = [this, id]() -> AssetMemory {
                const std::scoped_lock cache{assetCacheMutex_};
                const auto found = motionDatabases_.find(id);
                if (found == motionDatabases_.end())
                    return {};
                return {.cpuBytes = found->second->frameCount() * found->second->jointCount() * 16 +
                                    found->second->frameCount() * found->second->featureCount() * 4};
            };
        } else {
            if (!pack_ && !isModelExtension(source.extension().string()))
                return false;
            job.kind = AssetKind::Model;
            job.decode = [this, id, source, cooked = pack_ != nullptr] {
                std::optional<types::VisualAssetBundle> bundle;
                if (cooked) {
                    if (const auto bytes = cookedMeshProvider_ ? cookedMeshProvider_(id) : std::nullopt)
                        bundle = pack::readBundle(*bytes, [this, &id](const float done) {
                            assetManager_.report(id, "Decoding textures", done * 0.6f);
                        });
                } else {
                    bundle = decodeBundleFile(source);
                }
                if (!bundle)
                    throw std::runtime_error("cannot load asset " + id);
                assetManager_.report(id, "Preparing meshes", 0.6f);
                // Simplifying a mesh into its levels of detail is the slow half of an upload and
                // pure CPU work: do it here, on this thread, not on the one that owns the GPU.
                for (types::MeshData &mesh : bundle->meshes)
                    if (mesh.generateLods && !mesh.vertices.empty())
                        mesh.lodBuild = std::make_shared<const types::MeshLodBuild>(types::buildMeshLods(mesh));
                // So is averaging a texture down into its mips.
                assetManager_.report(id, "Preparing textures", 0.75f);
                types::prepareTextureMips(*bundle);
                const std::scoped_lock lock{preparedMutex_};
                prepared_[id] = std::make_shared<types::VisualAssetBundle>(std::move(*bundle));
            };
            job.prepare = [this, id](const double budgetMilliseconds) {
                std::shared_ptr<const types::VisualAssetBundle> bundle;
                {
                    const std::scoped_lock lock{preparedMutex_};
                    if (const auto found = prepared_.find(id); found != prepared_.end())
                        bundle = found->second;
                }
                // Gone: something needed it at once and has uploaded it already.
                if (!bundle || !visualEngine_)
                    return true;
                std::scoped_lock lock(gpuMutex_);
                return visualEngine_->prepareSceneData(bundle, budgetMilliseconds);
            };
            job.finalize = [this, id]() -> AssetMemory {
                std::scoped_lock lock(gpuMutex_);
                const ImportedModel *model = importedModel(id);
                if (model == nullptr)
                    throw std::runtime_error("cannot upload asset " + id);
                return model->memory;
            };
        }
        const bool queued = assetManager_.request(std::move(job));
        // No pool (YORK_SYNC_ASSETS): decoded already, so upload now, deterministically.
        if (queued && defaultAssetThreads() == 0)
            finalizeAssets(1.0e9);
        return queued || assetManager_.state(id) != AssetState::Unloaded;
    }

    void Engine::ensureProjectAssets(const Project &project) {
        if (projectAssetsFor_ && *projectAssetsFor_ == project.manifest)
            return;
        projectAssetsFor_ = project.manifest;
        auto database = std::make_shared<AssetDatabase>(project);
        setAssetLocator([database, project](std::string_view assetId) -> std::optional<std::filesystem::path> {
            const auto source = database->locate(assetId);
            if (!source)
                return std::nullopt;
            return project.resolve(*source);
        });
    }

    void Engine::prefetchPack() {
        if (!pack_)
            return;
        if (const char *off = std::getenv("YORK_NO_PREFETCH"); off != nullptr && off[0] == '1')
            return;
        std::size_t queued = 0;
        // Not all there is: a game may carry far more than fits in memory at once.
        AssetIds ids;
        collectAssetIds(pack_->read(pack::kPrefetchEntry).value_or(std::string{}), ids);
        for (const std::string &id : ids)
            if (requestAsset(id))
                ++queued;
        platform::boot::mark("assets: prefetch queued " + std::to_string(queued) + " from the game pack");
        // Sounds are read when they are first played: have the system fetch them from
        // the disk (a USB stick, perhaps) before a fight is waiting for one.
        if (!packWarmer_.joinable())
            packWarmer_ = std::thread{[this, pack = pack_] {
                try {
                    for (const std::string &name : pack->names())
                        if (stopWarming_)
                            return;
                        else if (name.starts_with(pack::kAudioPrefix))
                            pack->warm(name, stopWarming_);
                } catch (const std::exception &) {
                    // Whoever plays it will report it.
                }
            }};
    }

    void Engine::prefetchProject(const Project &project) {
        if (const char *off = std::getenv("YORK_NO_PREFETCH"); off != nullptr && off[0] == '1')
            return;
        if (pack_) {
            prefetchPack();   // a built game lists its own assets
            return;
        }
        platform::boot::mark("assets: prefetch begin");
        ensureProjectAssets(project);
        const AssetIds ids = projectAssetIds(project);
        std::size_t queued = 0;
        for (const std::string &id : ids)
            if (requestAsset(id))
                ++queued;
        platform::boot::mark("assets: prefetch queued " + std::to_string(queued) + " of " + std::to_string(ids.size()) + " ids");
    }

    void Engine::drainAssets() {
        if (!initialized_)
            return;
        platform::boot::mark("assets: draining");
        for (;;) {
            if (assetManager_.totals().pending == 0)
                break;
            reportLoading();
            if (finalizeAssets(250.0) == 0)
                std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
        reportLoading();
        platform::boot::mark("assets: all loaded");
    }

    void Engine::reportLoading() {
        const AssetLoading assets = assetManager_.loading();
        if (assets.pending == 0) {
            if (assetsLoading_.exchange(false) && loading_->ready())
                loading_->setStage("Ready");
            return;
        }
        assetsLoading_ = true;
        std::string stage = "Loading ";
        if (!assets.current.empty() && !assets.current.front().name.empty())
            stage += assets.current.front().name + " ";
        else
            stage += "assets ";
        loading_->setStage(stage + "(" + std::to_string(assets.ready + assets.failed + 1) + " of " +
                           std::to_string(assets.total) + ")");
    }

    std::size_t Engine::finalizeAssets(const double budgetMilliseconds) {
        // Decoded assets wait for the renderer: there is nothing to upload to before initialize().
        if (!initialized_)
            return 0;
        using Clock = std::chrono::steady_clock;
        const auto started = Clock::now();
        const std::size_t ran = assetManager_.finalizeSome(budgetMilliseconds);
        if (ran > 0 && platform::boot::enabled()) {
            const double took = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
            std::fprintf(stderr, "[assets] uploaded %zu in %.1f ms (budget %.1f)\n", ran, took, budgetMilliseconds);
        }
        return ran;
    }

    void Engine::repointMeshParts(const std::set<std::string, std::less<>> &assetIds) {
        if (assetIds.empty())
            return;
        for (Instance *instance : world_.descendants()) {
            auto *part = dynamic_cast<MeshPartInstance *>(instance);
            if (part == nullptr)
                continue;
            const std::string &key = part->meshAsset();
            std::string_view id;
            std::size_t index = 0;
            if (!splitAssetKey(key, id, index) || !assetIds.contains(id))
                continue;
            const CachedLookup hit = lookupCached(key);
            part->setMeshBounds(hit.bounds);
            part->setMeshAsset(key, hit.mesh.value_or(render::MeshId{}), hit.skin);
        }
    }

    void Engine::processAssetEvents() {
        const std::vector<AssetEvent> events = assetManager_.takeEvents();
        struct Pump { AssetService *service; ~Pump() { service->pump(); } } pump{assetService_};
        if (events.empty())
            return;
        std::set<std::string, std::less<>> readyModels;
        for (const AssetEvent &event : events) {
            if (!event.ok) {
                reportDiagnostic("asset " + event.id + " failed to load: " + event.error, LogLevel::Warning);
                continue;
            }
            const auto info = assetManager_.info(event.id);
            if (info && info->kind == AssetKind::Model)
                readyModels.insert(event.id);
        }
        // MeshParts that asked before the asset arrived get it now.
        repointMeshParts(readyModels);
        for (const AssetEvent &event : events) {
            AssetSettled.fire(event);
            assetService_->Settled.fire(event);
        }
    }

    bool Engine::unloadAsset(const std::string_view assetId) {
        const auto info = assetManager_.info(assetId);
        if (!info || info->state != AssetState::Ready)
            return false;
        if (info->kind == AssetKind::Motion) {
            const std::scoped_lock cache{assetCacheMutex_};
            motionDatabases_.erase(std::string{assetId});
            return assetManager_.forget(assetId);
        }
        if (info->kind == AssetKind::Image) {
            // One that has been drawn stays with the UI.
            return takePicture(assetId) != nullptr && assetManager_.forget(assetId);
        }
        // Still on screen, or shared with the landscape's copies: not ours to free.
        for (Instance *instance : world_.descendants())
            if (const auto *part = dynamic_cast<const MeshPartInstance *>(instance)) {
                std::string_view id;
                std::size_t index = 0;
                if (splitAssetKey(part->meshAsset(), id, index) && id == assetId)
                    return false;
            }
        render::SceneAssetHandles handles;
        {
            const std::scoped_lock cache{assetCacheMutex_};
            const auto found = meshAssets_.find(assetId);
            if (found == meshAssets_.end() || found->second.instanced)
                return false;
            handles = std::move(found->second.gpu);
            meshAssets_.erase(found);
            if (const auto clips = clipAssets_.find(assetId); clips != clipAssets_.end())
                clipAssets_.erase(clips);
        }
        {
            std::scoped_lock lock(gpuMutex_);
            retireVisual(std::move(handles));
        }
        return assetManager_.forget(assetId);
    }

    std::size_t Engine::reloadMeshAsset(const std::string_view assetId) {
        {
            const std::scoped_lock cache{assetCacheMutex_};
            if (const auto found = meshAssets_.find(assetId); found != meshAssets_.end())
                meshAssets_.erase(found);
            // Clips reload with the file too; tracks already loaded keep the
            // clip they were made from.
            if (const auto found = clipAssets_.find(assetId); found != clipAssets_.end())
                clipAssets_.erase(found);
        }
        std::size_t updated = 0;
        for (Instance *instance : world_.descendants()) {
            auto *part = dynamic_cast<MeshPartInstance *>(instance);
            if (part == nullptr)
                continue;
            const std::string &key = part->meshAsset();
            if (key != assetId && !(key.size() > assetId.size() && key.starts_with(assetId) && key[assetId.size()] == '#'))
                continue;
            part->setMeshBounds(meshBoundsForAsset(key));
            part->setMeshAsset(key, meshForAsset(key).value_or(render::MeshId{}), skinForAsset(key));
            ++updated;
        }
        return updated;
    }

    std::size_t Engine::meshCountForAsset(const std::string_view assetId) {
        try {
            const auto *model = importedModel(assetId);
            return model != nullptr ? model->meshes.size() : 0;
        } catch (const std::exception &) {
            return 0;
        }
    }

    Engine::~Engine() {
        // run() stops the worker on exit; this covers an Engine torn down while
        // a run loop is unwinding.
        stopSimWorker();
        stopWarming_ = true;
        if (packWarmer_.joinable())
            packWarmer_.join();
        defaultCameraDestroyingConnection_.disconnect();
    }

    void Engine::initialize() {
        if (initialized_)
            return;
        platform::boot::mark("engine: initialize begin");
        loading_->enter(LoadingService::Phase::Renderer, "Starting the renderer");
        if (visualEngine_) visualEngine_->initialize();
        detectGraphicsPreset();
        platform::boot::mark("engine: renderer initialized");
        loading_->enter(LoadingService::Phase::Materials, "Preparing materials");

        types::VisualAssetBundle primitiveParts;
        primitiveParts.name = "YorkEngine built-in parts";
        auto meshes = detail::makePrimitivePartMeshes();
        for (auto &mesh : meshes)
            primitiveParts.meshes.push_back(std::move(mesh));
        const render::SceneAssetHandles handles = uploadVisual(primitiveParts);
        visualScene_.setPartMesh(Part::Shape::Box, handles.meshes.at(0));
        visualScene_.setPartMesh(Part::Shape::Cylinder, handles.meshes.at(1));
        visualScene_.setPartMesh(Part::Shape::Ball, handles.meshes.at(2));
        visualScene_.setPartMesh(Part::Shape::Capsule, handles.meshes.at(3));
        platform::boot::mark("engine: primitive meshes uploaded");

        // Generate and upload the built-in procedural materials once, then hand
        // the World their directory so scripts can set part.Material by name.
        const render::SceneAssetHandles materialHandles = uploadVisual(buildMaterialBundle());
        materials_.bind(materialHandles.materials);
        platform::boot::mark("engine: procedural materials uploaded");
        // One grid every WaterBody lays its surface on, wearing the standing-
        // water material (a Blend water shader is the renderer's later work).
        {
            types::VisualAssetBundle water;
            water.name = "YorkEngine water surface";
            water.meshes.push_back(WaterBodyInstance::surfaceGridMesh());
            const render::SceneAssetHandles surface = uploadVisual(water);
            waters_.setSurface(surface.meshes.at(0), materials_.id(SurfaceMaterial::Puddle));
        }
        // Liquid that goes under the surface of open water joins it.
        fluids_.setWater(
            [this] {
                std::vector<::york::fluid::StepParams::Water> regions;
                for (const WaterBodyInstance::Plane &plane : waters_.regions())
                    regions.push_back({.min = plane.min, .max = plane.max, .level = plane.level,
                                       .slopeX = plane.slopeX, .slopeZ = plane.slopeZ});
                return regions;
            },
            [this](const glm::vec3 position, const std::uint64_t units) { waters_.absorb(position, units); });
        waters_.setFocus([this]() -> std::optional<glm::vec3> {
            const CameraInstance *camera = observer_ != nullptr ? observer_->currentCamera() : nullptr;
            if (camera == nullptr || camera->isDestroyed()) return std::nullopt;
            return camera->worldPosition();
        });
        // Photographic materials from assets/materials, decoded and uploaded
        // the first time a script names one. Absent assets leave only the
        // procedural set; YORK_PROCEDURAL_MATERIALS=1 forces that.
        const char *proceduralOnly = std::getenv("YORK_PROCEDURAL_MATERIALS");
        if (proceduralOnly == nullptr || proceduralOnly[0] != '1') {
            pbrMaterials_.setGpu({
                .upload = [this](const types::VisualAssetBundle &bundle) {
                    std::scoped_lock lock(gpuMutex_);
                    return uploadVisual(bundle);
                },
                .swap = [this](const render::MaterialId a, const render::MaterialId b) {
                    std::scoped_lock lock(gpuMutex_);
                    if (visualEngine_) visualEngine_->swapMaterialResources(a, b);
                },
                .retire = [this](render::SceneAssetHandles handles) {
                    std::scoped_lock lock(gpuMutex_);
                    retireVisual(std::move(handles));
                },
            });
            if (const std::filesystem::path assetRoot = PbrMaterialStore::locateAssetRoot(); !assetRoot.empty())
                pbrMaterials_.scan(assetRoot);
            materials_.setPbrStore(&pbrMaterials_);
        }
        world_.setMaterialLibrary(&materials_);
        platform::boot::mark("engine: PBR materials scanned");
        loading_->enter(LoadingService::Phase::Project, "Loading the game");

        initialized_ = true;
        // Terrain/foliage GPU uploads can be triggered from scripts (sim
        // worker) as well as from the main-thread gather, so each touches the
        // GPU under gpuMutex_, serialising against renderFrame.
        landscape_.setGpu(
            [this](const types::VisualAssetBundle &bundle) {
                std::scoped_lock lock(gpuMutex_);
                return uploadVisual(bundle);
            },
            [this](render::SceneAssetHandles handles) {
                std::scoped_lock lock(gpuMutex_);
                retireVisual(std::move(handles));
            },
            [this](const std::string_view assetId) -> std::optional<Landscape::ModelData> {
                std::scoped_lock lock(gpuMutex_);
                const ImportedModel *model = importedModel(assetId, true);
                if (model == nullptr)
                    return std::nullopt;
                Landscape::ModelData data{.meshes = model->meshes, .objects = model->objects};
                for (const LocalBounds &bounds : model->bounds)
                    data.bounds.emplace_back(bounds.min, bounds.max);
                return data;
            });
    }

    void Engine::drawBootFrame() {
        auto *ui = getService<UiService>();
        auto *shell = getService<ShellService>();
        if (ui == nullptr || shell == nullptr || !visualEngine_ || !initialized_.load(std::memory_order_acquire))
            return;
        float progress = loading_->progress();
        if (const AssetLoading assets = assetManager_.loading(); assets.pending > 0)
            progress = 0.85f + 0.15f * static_cast<float>(assets.fraction);
        shell->setLoading(true, progress, loading_->stage());
        if (!shell->isEnabled(ShellUi::LoadingScreen))
            return;
        // The boot thread holds this for GPU uploads; a skipped frame is cheaper than a stalled pump.
        std::unique_lock lock(gpuMutex_, std::try_to_lock);
        if (!lock.owns_lock())
            return;
        int windowWidth = 0, windowHeight = 0;
        glfwGetWindowSize(window_->nativeHandle(), &windowWidth, &windowHeight);
        const auto [framebufferWidth, framebufferHeight] = window_->framebufferSize();
        if (windowWidth <= 0 || windowHeight <= 0 || framebufferWidth <= 0 || framebufferHeight <= 0)
            return;
        ui->setSurface({static_cast<float>(windowWidth), static_cast<float>(windowHeight)},
                       static_cast<float>(framebufferWidth) / static_cast<float>(windowWidth));
        ui->layout();
        render::RenderFrame frame{.ambientColor = glm::vec3{0.0f}};
        frame.ui = &ui->buildDrawData();
        visualEngine_->renderFrame(frame);
        ui->frameSubmitted();
        platform::boot::noteSplashFrame();
    }

    void Engine::runWithBoot(const std::function<void()> &boot, UpdateFunction update) {
        if (headless_ || !window_) {
            boot();
            run(std::move(update));
            return;
        }
        // Scripts the boot work runs may touch the window; those calls queue
        // here and replay below, on this thread, as in the overlapped loop.
        auto *windowService = getService<WindowService>();
        if (windowService != nullptr)
            windowService->beginDeferred();

        std::atomic<bool> finished{false};
        std::exception_ptr failure;
        std::thread bootThread([&] {
            try {
                boot();
                // A game that switched the default screen off draws its own, which needs
                // frames and script ticks: let the loop stream the rest in behind it.
                const auto *shell = getService<ShellService>();
                if (shell == nullptr || shell->isEnabled(ShellUi::LoadingScreen))
                    drainAssets();
            } catch (...) {
                failure = std::current_exception();
            }
            finished.store(true, std::memory_order_release);
            glfwPostEmptyEvent();   // wake the pump below at once
        });

        // The pump. Waking on events (and on queued work, which posts one)
        // keeps latency low without spinning; the timeout bounds the gap
        // between pumps whatever else happens.
        using Clock = std::chrono::steady_clock;
        auto lastPump = Clock::now();
        auto lastDraw = lastPump - std::chrono::seconds{1};
        if (auto *ui = getService<UiService>()) ui->setExternalOnly(true);
        while (!finished.load(std::memory_order_acquire)) {
            // Start to start: the longest the window went unserved.
            const auto start = Clock::now();
            platform::boot::notePumpGap(std::chrono::duration<double, std::milli>(start - lastPump).count());
            lastPump = start;
            platform::Window::pollEvents();
            window_->runMainThreadTasks();
            if (windowService != nullptr)
                windowService->runMainThreadWork();
            if (start - lastDraw >= std::chrono::milliseconds{16}) {
                lastDraw = start;
                drawBootFrame();
            }
            glfwWaitEventsTimeout(0.004);
        }
        bootThread.join();
        if (auto *ui = getService<UiService>()) ui->setExternalOnly(false);
        if (auto *shell = getService<ShellService>()) shell->setLoading(false, 1.0f, {});
        // Work the boot thread queued just before it finished.
        window_->runMainThreadTasks();
        if (windowService != nullptr)
            windowService->endDeferred();
        platform::boot::mark("boot: finished, entering run loop");
        if (failure)
            std::rethrow_exception(failure);
        run(std::move(update));
    }

    void Engine::run(UpdateFunction update) {
        initialize();
        if (headless_) {
            runHeadless(update);
            return;
        }
        // Kill switch: the exact pre-overlap loop, for A/B comparison and as a
        // fallback if the overlapped path ever misbehaves on a platform.
        if (const char *serial = std::getenv("YORK_SERIAL_FRAME"); !window_ || (serial && serial[0] == '1')) {
            runSerial(update);
            return;
        }

        // Overlapped loop: the simulation of frame k runs on simWorker_ while
        // the main thread submits the render snapshot of frame k-1. Window and
        // GPU calls the sim path can reach are routed to the main thread
        // (WindowService deferral; captured geometry for updateUi; gpuMutex_).
        auto *windowService = getService<WindowService>();
        if (windowService != nullptr)
            windowService->beginDeferred();
        deferWindowQueries_ = true;
        // Played, not tested or edited: smooth motion over exact poses.
        const char *blend = std::getenv("YORK_BLEND_TICKS");
        blendTicks_ = blend == nullptr || blend[0] != '0';
        // From here on scripts never wait for an asset (the boot was allowed to).
        setAsyncAssets(defaultAssetThreads() > 0);
        startSimWorker();

        auto previous = std::chrono::steady_clock::now();
        bool haveSnapshot = false;
        int gatherSlot = 0;
        int framesRun = 0;
        double droppedBefore = simulation_.timeDropped();
        // When the input of the last few frames was read, the newest first.
        std::array<std::chrono::steady_clock::time_point, 4> inputRead;
        inputRead.fill(previous);
        while (!quitRequested() && (frameLimit_ <= 0 || framesRun++ < frameLimit_)) {
            // Wait for the GPU before reading the input, not after: what the player
            // did meanwhile is then in this frame instead of the next one.
            if (haveSnapshot) {
                const CpuSection timed{CpuFrameProfiler::Submit};
                visualEngine_->waitForFrameSlot();
                // The slot was last used two turns ago, for the frame before that.
                if (CpuFrameProfiler::instance().enabled())
                    CpuFrameProfiler::instance().addInputDelay(std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - inputRead[2]).count());
            }
            {
                const CpuSection timed{CpuFrameProfiler::Poll};
                // All GLFW and window-system work stays on the main thread here.
                platform::Window::pollEvents();
                if (windowService != nullptr)
                    windowService->runMainThreadWork();   // apply queued window changes, refresh the getter cache
                captureWindowGeometry();                  // feed updateUi, which runs on the worker
            }
            if (quitRequested())
                break;

            const auto now = std::chrono::steady_clock::now();
            const float deltaSeconds =
                std::chrono::duration<float>(now - previous).count();
            previous = now;

            // Input is sampled on the main thread, before the job that reads it.
            std::shift_right(inputRead.begin(), inputRead.end(), 1);
            inputRead[0] = now;
            if (auto *input = getService<InputService>()) input->update(deltaSeconds);

            // Simulate frame k on the worker; render the previous snapshot now.
            launchSimJob([this, update, deltaSeconds] {
                const CpuSection timed{CpuFrameProfiler::SimJob};
                if (update)
                    update(deltaSeconds);
                step(deltaSeconds, {.updateInput = false});
                // Only the previous snapshot's owned vertex copy is being
                // submitted. Skin and simulate cloth while the GPU is busy.
                const auto *camera = observer_ ? observer_->currentCamera() : nullptr;
                const CpuSection prepare{CpuFrameProfiler::Prepare};
                if (camera && !camera->isDestroyed())
                    animation_.prepareRender(camera->worldPFrame().position);
            });
            if (haveSnapshot) {
                const CpuSection timed{CpuFrameProfiler::Submit};
                submitFrame(snapshots_[1 - gatherSlot]);
                if (!firstFrameMarked_) {
                    firstFrameMarked_ = true;
                    platform::boot::mark("run: first frame submitted");
                    platform::boot::report();
                }
            }
            // The main thread would only wait for the simulation here: upload what the
            // asset threads decoded, a couple of milliseconds a frame at most.
            {
                const CpuSection timed{CpuFrameProfiler::Assets};
                finalizeAssets(2.0);
            }
            {
                const CpuSection timed{CpuFrameProfiler::JoinWait};
                joinSimJob();
            }
            if (autoGraphics_ && graphics_ != nullptr) {
                const double dropped = simulation_.timeDropped();
                if (graphics_->notePace(deltaSeconds, dropped - droppedBefore))
                    std::cerr << "[graphics] the game cannot keep up: preset " << graphics_->settings().preset << '\n';
                droppedBefore = dropped;
            }
            if (graphics_ != nullptr && window_ && visualEngine_) {
                const auto [width, height] = window_->framebufferSize();
                if (graphics_->noteGpu(deltaSeconds, visualEngine_->takeGpuFrameMs(), 1.0e-6 * width * height))
                    std::cerr << "[graphics] the GPU cannot keep up: Low draws " << graphics_->settings().pixelBudget
                              << " million pixels" << '\n';
            }

            // The world is now the post-frame-k state; snapshot it for the next
            // iteration's submit (the other slot stays readable for this one).
            {
                const CpuSection timed{CpuFrameProfiler::Gather};
                gatherFrame(snapshots_[gatherSlot]);
            }
            haveSnapshot = true;
            gatherSlot = 1 - gatherSlot;
            if (CpuFrameProfiler::instance().enabled())
                CpuFrameProfiler::instance().endFrame(deltaSeconds * 1000.0);
        }

        joinSimJob();
        stopSimWorker();
        deferWindowQueries_ = false;
        if (windowService != nullptr)
            windowService->endDeferred();
    }

    bool Engine::quitRequested() const noexcept {
        return quitRequested_.load(std::memory_order_relaxed) || (window_ && window_->shouldClose());
    }

    void Engine::requestQuit() noexcept { quitRequested_.store(true, std::memory_order_relaxed); }

    // The dedicated-server loop: no window, no GPU, no snapshots. It paces
    // itself at `tickRate` and feeds the same step() every other host uses, so
    // physics, scripts and animation behave identically.
    void Engine::runHeadless(const UpdateFunction &update) {
        using Clock = std::chrono::steady_clock;
        const auto period = std::chrono::duration_cast<Clock::duration>(
            std::chrono::duration<double>(1.0 / std::max(headlessTickRate_, 1.0)));
        auto previous = Clock::now();
        auto next = previous + period;
        int framesRun = 0;
        while (!quitRequested() && (frameLimit_ <= 0 || framesRun++ < frameLimit_)) {
            const auto now = Clock::now();
            const float deltaSeconds = std::chrono::duration<float>(now - previous).count();
            previous = now;
            if (update)
                update(deltaSeconds);
            step(deltaSeconds, {.updateInput = false});
            // A late frame does not try to catch up (the physics already
            // runs its own capped catch-up); it just schedules the next one.
            next = std::max(next + period, Clock::now());
            std::this_thread::sleep_until(next - period / 2);
        }
    }

    render::SceneAssetHandles Engine::uploadVisual(const types::VisualAssetBundle &data) {
        if (visualEngine_)
            return visualEngine_->loadSceneData(data);
        // Headless: nothing is uploaded, but the scene code still wants a
        // handle per mesh and material, so hand out distinct dummy ids.
        render::SceneAssetHandles handles;
        for (std::size_t i = 0; i < data.meshes.size(); ++i)
            handles.meshes.push_back(render::MeshId{++syntheticVisualId_});
        for (std::size_t i = 0; i < data.materials.size(); ++i)
            handles.materials.push_back(render::MaterialId{++syntheticVisualId_});
        handles.bundle = ++syntheticVisualId_;
        return handles;
    }

    void Engine::retireVisual(render::SceneAssetHandles handles) {
        if (visualEngine_)
            visualEngine_->releaseSceneData(std::move(handles));
    }

    void Engine::runSerial(const UpdateFunction &update) {
        auto previous = std::chrono::steady_clock::now();
        int framesRun = 0;
        while (!quitRequested() && (frameLimit_ <= 0 || framesRun++ < frameLimit_)) {
            if (window_) platform::Window::pollEvents();
            if (quitRequested())
                break;

            const auto now = std::chrono::steady_clock::now();
            const float deltaSeconds =
                std::chrono::duration<float>(now - previous).count();
            previous = now;

            if (auto *input = getService<InputService>()) input->update(deltaSeconds);
            if (update)
                update(deltaSeconds);
            step(deltaSeconds, {.updateInput = false});
            renderWorld();
            if (!firstFrameMarked_) {
                firstFrameMarked_ = true;
                platform::boot::mark("run: first frame submitted");
                platform::boot::report();
            }
        }
    }

    void Engine::startSimWorker() {
        simWorkerStop_ = false;
        simJobReady_ = false;
        simJobDone_ = true;
        simWorker_ = std::thread([this] {
#if defined(__APPLE__)
            // This thread participates in the solver alongside its workers.
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
            for (;;) {
                std::function<void()> job;
                {
                    std::unique_lock lock(simMutex_);
                    simCv_.wait(lock, [this] { return simJobReady_ || simWorkerStop_; });
                    if (simWorkerStop_ && !simJobReady_)
                        return;
                    job = std::move(simJob_);
                    simJob_ = nullptr;
                    simJobReady_ = false;
                }
                job();
                {
                    std::lock_guard lock(simMutex_);
                    simJobDone_ = true;
                }
                simCv_.notify_all();
            }
        });
    }

    void Engine::stopSimWorker() {
        if (!simWorker_.joinable())
            return;
        {
            std::lock_guard lock(simMutex_);
            simWorkerStop_ = true;
        }
        simCv_.notify_all();
        simWorker_.join();
    }

    void Engine::launchSimJob(std::function<void()> job) {
        {
            std::lock_guard lock(simMutex_);
            simJob_ = std::move(job);
            simJobReady_ = true;
            simJobDone_ = false;
        }
        simCv_.notify_all();
    }

    void Engine::joinSimJob() {
        std::unique_lock lock(simMutex_);
        for (;;) {
            simCv_.wait(lock, [this] { return simJobDone_ || (pendingCapture_ != nullptr && !pendingCapture_->done); });
            if (pendingCapture_ != nullptr && !pendingCapture_->done) {
                // A script on the worker asked for a capture and is waiting
                // for it: the World is quiet (its only writer is blocked), so
                // render it here, on the thread that owns the window and GPU.
                CaptureRequest &request = *pendingCapture_;
                lock.unlock();
                try {
                    request.result = captureCamera(request.camera, request.width, request.height, request.includeUi);
                } catch (...) {
                    request.error = std::current_exception();
                }
                lock.lock();
                request.done = true;
                simCv_.notify_all();
                continue;
            }
            if (simJobDone_)
                return;
        }
    }

    CameraCapture Engine::scriptCapture(const CameraInstance *camera, const std::uint32_t width,
                                        const std::uint32_t height, const bool includeUi) {
        if (headless_)
            throw std::runtime_error("this engine is headless (a dedicated server): it has no renderer to capture with");
        const bool onWorker = simWorker_.joinable() && std::this_thread::get_id() == simWorker_.get_id();
        if (!onWorker)
            return captureCamera(camera, width, height, includeUi);
        CaptureRequest request{.camera = camera, .width = width, .height = height, .includeUi = includeUi};
        {
            std::unique_lock lock(simMutex_);
            pendingCapture_ = &request;
            simCv_.notify_all();
            simCv_.wait(lock, [&request] { return request.done; });
            pendingCapture_ = nullptr;
        }
        if (request.error)
            std::rethrow_exception(request.error);
        return std::move(request.result);
    }

    CameraCapture Engine::captureCamera(const CameraInstance *camera, std::uint32_t width, std::uint32_t height,
                                        const bool includeUi) {
        initialize();
        requireGpu();
        const CameraInstance *target = camera != nullptr ? camera
            : observer_ != nullptr ? observer_->currentCamera() : nullptr;
        if (target == nullptr || target->isDestroyed())
            throw std::runtime_error("there is no camera to capture from");
        if (width == 0 || height == 0) {
            if (window_) {
                const auto [framebufferWidth, framebufferHeight] = window_->framebufferSize();
                width = static_cast<std::uint32_t>(std::max(framebufferWidth, 1));
                height = static_cast<std::uint32_t>(std::max(framebufferHeight, 1));
            } else {
                const auto extent = visualEngine_->getViewportExtent().value_or(vk::Extent2D{1, 1});
                width = extent.width;
                height = extent.height;
            }
        }
        constexpr std::uint32_t maxEdge = 8192;
        if (width > maxEdge || height > maxEdge)
            throw std::runtime_error("capture size " + std::to_string(width) + "x" + std::to_string(height) +
                                     " exceeds the " + std::to_string(maxEdge) + " px limit");

        // Render into an offscreen target of the requested size, then put the
        // window's own view mode back however this ends.
        const std::optional<vk::Extent2D> previous = visualEngine_->getViewportExtent();
        struct Restore {
            render::VisualEngine &visual;
            std::optional<vk::Extent2D> extent;
            ~Restore() {
                visual.setViewportExtent(extent);
                visual.invalidateTemporalHistory();
            }
        } restore{*visualEngine_, previous};
        visualEngine_->setViewportExtent(vk::Extent2D{width, height});
        visualEngine_->invalidateTemporalHistory();
        renderWorld(target, includeUi);
        const render::CapturedImage captured = visualEngine_->captureViewport();

        CameraCapture result{.width = captured.extent.width, .height = captured.extent.height, .rgba = captured.pixels};
        const bool bgra = captured.format == vk::Format::eB8G8R8A8Srgb || captured.format == vk::Format::eB8G8R8A8Unorm;
        for (std::size_t i = 0; i + 3 < result.rgba.size(); i += 4) {
            if (bgra) std::swap(result.rgba[i], result.rgba[i + 2]);
            result.rgba[i + 3] = 255;
        }
        return result;
    }

    void Engine::captureWindowGeometry() {
        if (!window_)
            return;
        if (GLFWwindow *native = window_->nativeHandle())
            glfwGetWindowSize(native, &capturedWindowWidth_, &capturedWindowHeight_);
        const auto [framebufferWidth, framebufferHeight] = window_->framebufferSize();
        capturedFramebufferWidth_ = framebufferWidth;
        capturedFramebufferHeight_ = framebufferHeight;
        capturedViewport_ = visualEngine_->getViewportExtent();
        capturedSceneExtent_ = visualEngine_->sceneExtent();
    }

    void Engine::step(const float deltaSeconds, const StepOptions options) {
        initialize();
        // Last frame's picture is taken: everything back where the physics has it.
        simulation_.showTicked();
        // Scripts hear about loading phases on the thread that runs them.
        if (options.runScripts) {
            reportLoading();
            loading_->pump();
        }
        // Hosts without the overlapped loop (the editor, tests, servers) upload here; the
        // overlapped loop does it on the main thread while the simulation runs.
        if (!deferWindowQueries_)
            finalizeAssets(2.0);
        processAssetEvents();
        if (network_ != nullptr && network_->running())
            network_->update(clockNow());
        if (options.updateInput)
            if (auto *input = getService<InputService>()) input->update(deltaSeconds);
        // A client does not simulate the server's world; it shows what it is sent, and runs only what it owns.
        if (options.simulate && (network_ == nullptr || network_->role() != NetworkService::Role::Client || !network_->replicatesWorld() || network_->ownsAnything())) {
            const CpuSection timed{CpuFrameProfiler::Physics};
            landscape_.updateTreePhysics(deltaSeconds);
            const std::uint64_t ticks = simulation_.ticksRun();
            const double dropped = simulation_.timeDropped();
            simulation_.advance(deltaSeconds);
            CpuFrameProfiler::instance().addTicks(static_cast<double>(simulation_.ticksRun() - ticks), simulation_.timeDropped() - dropped);
            CpuFrameProfiler::instance().setTickCosts(simulation_.costs(), simulation_.diagnostics().islands);
        }
        // The liquid's reports since the last frame: Impacted fires before
        // the scripts' Heartbeat, stains spread and dry with the physics.
        if (options.simulate) {
            const CpuSection timed{CpuFrameProfiler::Fluids};
            fluids_.update(deltaSeconds * simulation_.timeScale());
            particles_.update(deltaSeconds * simulation_.timeScale());
        }
        waters_.update();
        if (options.runScripts) {
            const CpuSection timed{CpuFrameProfiler::Heartbeat};
            scripting_->heartbeat(deltaSeconds);
        }
        // After Heartbeat so a track a script plays this frame poses this
        // frame. Slow motion slows animation with physics; Edit and Pause
        // hold every pose.
        if (options.simulate || options.runScripts) {
            {
                const CpuSection timed{CpuFrameProfiler::Animation};
                animation_.update(deltaSeconds * simulation_.timeScale());
                // The day clock, cloud drift and gusts run with the game too.
                environment_.update(deltaSeconds * simulation_.timeScale());
            }
            if (blendTicks_ && options.simulate)
                simulation_.showBetweenTicks();
            // Animated poses are final for this frame; scripts may now correct
            // them (foot IK, look-at) without the Animators overwriting it.
            if (options.runScripts) {
                const CpuSection timed{CpuFrameProfiler::PreRender};
                scripting_->preRender(deltaSeconds * simulation_.timeScale());
            }
        }
        for (const auto &diagnostic : animation_.takeDiagnostics()) {
            reportDiagnostic(diagnostic);
        }
        if (auto *audio = getService<AudioService>()) {
            const CpuSection timed{CpuFrameProfiler::Audio};
            // Editor Edit mode and Pause hold the sound still too.
            audio->setSuspended(!options.simulate && !options.runScripts);
            audio->update(deltaSeconds);
        }
        // After the scripts' Heartbeat, so this frame's UI changes are laid
        // out (AbsoluteSize) before rendering; UI events fire from here.
        {
            const CpuSection timed{CpuFrameProfiler::Ui};
            updateUi(deltaSeconds, options.runScripts);
        }
        if (options.runScripts)
            applyRequestedScene();
        for (const auto &diagnostic : scripting_->takeDiagnostics()) {
            reportDiagnostic(diagnostic);
        }
    }

    void Engine::render(const CameraInstance *camera) {
        initialize();
        renderWorld(camera);
    }

    render::SceneAssetHandles Engine::loadSceneData(const types::VisualAssetBundle &data) {
        if (!initialized_)
            throw std::logic_error("initialize Engine before loading visual assets");
        return uploadVisual(data);
    }

    float Engine::viewportHeightPx(const int windowHeight) const {
        if (!visualEngine_)
            return static_cast<float>(windowHeight);
        if (const auto viewport = visualEngine_->getViewportExtent(); viewport && viewport->height > 0)
            return static_cast<float>(viewport->height);
        return static_cast<float>(windowHeight);
    }

    void Engine::streamMaterials(const std::span<const render::RenderItem> items, const render::RenderCamera &camera,
                                 const float viewportHeightPx) {
        if (pbrMaterials_.names().empty())
            return;
        // Pixels one metre spans at one metre from the camera: the screen's
        // sharpness demand that PbrMaterialStore turns into texture tiers.
        const float pxPerMetreAtUnit = viewportHeightPx * 0.5f * camera.projection[1][1];
        pbrMaterials_.observe(items, glm::vec3{glm::inverse(camera.view)[3]}, std::abs(pxPerMetreAtUnit));
        pbrMaterials_.update(std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    void Engine::renderWorld(const CameraInstance *cameraOverride, const bool drawUi) {
        if (!visualEngine_)
            return;   // headless: nothing to draw
        const CameraInstance *camera = cameraOverride != nullptr ? cameraOverride
            : observer_ != nullptr ? observer_->currentCamera() : nullptr;
        applyGraphicsChanges();
        const bool hasCamera = camera != nullptr && !camera->isDestroyed();
        const auto viewportSize = visualEngine_->getViewportExtent().value_or(vk::Extent2D{1, 1});
        const auto [width, height] = window_ ? window_->framebufferSize()
            : std::pair{static_cast<int>(viewportSize.width), static_cast<int>(viewportSize.height)};
        if (width <= 0 || height <= 0)
            return;
        auto *uiService = drawUi ? getService<UiService>() : nullptr;
        if (!hasCamera) {
            // The standalone player just keeps the last image. An offscreen
            // host still needs its overlay (the editor UI) every frame, so it
            // gets an empty scene instead.
            if (visualEngine_->getViewportExtent()) {
                render::RenderFrame empty{.ambientColor = ambientColor_};
                empty.ui = uiService != nullptr ? &uiService->buildDrawData() : nullptr;
                visualEngine_->renderFrame(empty);
                if (uiService != nullptr) uiService->frameSubmitted();
            }
            return;
        }
        // Offscreen (editor viewport) frames are shaped by the panel, not the
        // window. A collapsed panel still renders so the overlay keeps running.
        float aspect = static_cast<float>(width) / static_cast<float>(height);
        if (const auto viewport = visualEngine_->getViewportExtent();
            viewport && viewport->width > 0 && viewport->height > 0)
            aspect = static_cast<float>(viewport->width) / static_cast<float>(viewport->height);
        animation_.prepareRender(camera->worldPFrame().position);
        // A Sky adds the sun or moon (first: it casts the shadows) and
        // replaces the flat ambient colour with light from the sky itself.
        const auto &sceneLights = visualScene_.lights();
        frameLights_.assign(sceneLights.begin(), sceneLights.end());
        render::SkySettings sky;
        const bool hasSky = environment_.apply(sky, frameLights_);
        render::PostProcessSettings post;
        environment_.applyPost(post);
        if (graphics_ != nullptr) graphics_->constrain(post);
        const render::RenderCamera renderCamera = camera->renderCamera(aspect);
        const auto sceneItems = visualScene_.renderItems();
        visualScene_.copyRenderItems(frameItems_, framePacketRevision_);
        visualScene_.takeStains(frameItems_, frameStains_);
        streamMaterials(frameItems_, renderCamera, viewportHeightPx(height));
        frameBatches_.clear();
        frameFluids_.clear();
        // Opt-in timing for the per-frame vegetation rebuild (YORK_FRAME_TIMING=1),
        // the engine-side companion to the renderer's own stage timing.
        static const bool timeBuild = std::getenv("YORK_FRAME_TIMING") != nullptr;
        if (timeBuild) {
            using Clock = std::chrono::steady_clock;
            static Clock::time_point lastReport = Clock::now();
            static double accumulated = 0.0;
            static std::uint64_t frames = 0;
            const auto started = Clock::now();
            landscape_.build(renderCamera.projection * renderCamera.view, glm::vec3{glm::inverse(renderCamera.view)[3]},
                             frameItems_, frameBatches_);
            accumulated += std::chrono::duration<double, std::milli>(Clock::now() - started).count();
            ++frames;
            if (const auto now = Clock::now(); now - lastReport >= std::chrono::seconds{1}) {
                std::cerr << "[frame] landscape.build " << accumulated / static_cast<double>(frames) << " ms/frame ("
                          << frameBatches_.size() << " instance batches)\n";
                accumulated = 0.0;
                frames = 0;
                lastReport = now;
            }
        } else {
            landscape_.build(renderCamera.projection * renderCamera.view, glm::vec3{glm::inverse(renderCamera.view)[3]},
                             frameItems_, frameBatches_);
        }
        // Liquids: their surfaces for the fluid renderer, their drops'
        // shadows as instanced batches after the vegetation's.
        fluids_.build(frameFluids_);
        particles_.build(glm::vec3{glm::inverse(renderCamera.view)[3]});
        fluids_.deliver(visualEngine_->takeLiquidResults());
        frameLiquid_ = fluids_.takeFrame();
        render::RenderFrame frame{
            .camera = renderCamera,
            .ambientColor = hasSky ? glm::vec3{0.0f} : ambientColor_,
            .items = frameItems_,
            .instanced = frameBatches_,
            .fluids = frameFluids_,
            .particles = particles_.sprites(),
            .ribbons = particles_.ribbons(),
            .liquid = frameLiquid_ ? &*frameLiquid_ : nullptr,
            .lights = frameLights_,
            .vignettes = visualScene_.vignettes(),
            .post = post,
            .sky = sky,
            .ui = uiService != nullptr ? &uiService->buildDrawData() : nullptr,
            .indexedScenePrefix = sceneItems.size(),
            .spatialRevision = visualScene_.spatialRevision(),
        };
        visualEngine_->renderFrame(frame);
        if (uiService != nullptr) uiService->frameSubmitted();
    }

    void Engine::gatherFrame(FrameSnapshot &snapshot) {
        // The data half of renderWorld, run on the main thread after the sim
        // job joins: everything the renderer reads is copied into Engine-owned
        // storage so submitFrame can run concurrently with the next sim job.
        snapshot.valid = false;
        snapshot.liquid.reset();
        snapshot.hasUi = false;
        // Stable entries in snapshot.items belong to this slot and can be
        // reused even though its live backing stores are rewritten below.
        snapshot.stainImpactStore.clear();
        snapshot.batches.clear();
        snapshot.transformStore.clear();
        snapshot.lights.clear();
        snapshot.vignettes.clear();
        snapshot.particles.clear();
        snapshot.ribbons.clear();

        const CameraInstance *camera = observer_ != nullptr ? observer_->currentCamera() : nullptr;
        applyGraphicsChanges();
        const bool hasCamera = camera != nullptr && !camera->isDestroyed();
        const auto viewportSize = visualEngine_->getViewportExtent().value_or(vk::Extent2D{1, 1});
        const auto [width, height] = window_ ? window_->framebufferSize()
            : std::pair{static_cast<int>(viewportSize.width), static_cast<int>(viewportSize.height)};
        if (width <= 0 || height <= 0)
            return;   // zero-size target: nothing to submit this frame (matches renderWorld)
        auto *uiService = getService<UiService>();
        if (!hasCamera) {
            // Standalone player with no camera keeps the last image (skip). An
            // offscreen host still draws its overlay over an empty scene.
            if (visualEngine_->getViewportExtent()) {
                snapshot.items.clear();
                snapshot.indexedScenePrefix = 0;
                snapshot.packetRevision = 0;
                snapshot.spatialRevision = 0;
                snapshot.ambientColor = ambientColor_;
                if (uiService != nullptr) {
                    snapshot.ui = uiService->buildDrawData();
                    snapshot.hasUi = true;
                    uiService->frameSubmitted();
                }
                snapshot.valid = true;
            }
            return;
        }
        float aspect = static_cast<float>(width) / static_cast<float>(height);
        if (const auto viewport = visualEngine_->getViewportExtent();
            viewport && viewport->width > 0 && viewport->height > 0)
            aspect = static_cast<float>(viewport->width) / static_cast<float>(viewport->height);
        const auto &sceneLights = visualScene_.lights();
        snapshot.lights.assign(sceneLights.begin(), sceneLights.end());
        render::SkySettings sky;
        const bool hasSky = environment_.apply(sky, snapshot.lights);
        render::PostProcessSettings post;
        environment_.applyPost(post);
        if (graphics_ != nullptr) graphics_->constrain(post);
        const render::RenderCamera renderCamera = camera->renderCamera(aspect);

        const auto &sceneItems = visualScene_.renderItems();
        visualScene_.copyRenderItems(frameItems_, framePacketRevision_);
        visualScene_.takeStains(frameItems_, frameStains_);
        streamMaterials(frameItems_, renderCamera, viewportHeightPx(height));
        frameBatches_.clear();
        frameFluids_.clear();
        static const bool timeBuild = std::getenv("YORK_FRAME_TIMING") != nullptr;
        if (timeBuild) {
            using Clock = std::chrono::steady_clock;
            static Clock::time_point lastReport = Clock::now();
            static double accumulated = 0.0;
            static std::uint64_t frames = 0;
            const auto started = Clock::now();
            landscape_.build(renderCamera.projection * renderCamera.view, glm::vec3{glm::inverse(renderCamera.view)[3]},
                             frameItems_, frameBatches_);
            accumulated += std::chrono::duration<double, std::milli>(Clock::now() - started).count();
            ++frames;
            if (const auto now = Clock::now(); now - lastReport >= std::chrono::seconds{1}) {
                std::cerr << "[frame] landscape.build " << accumulated / static_cast<double>(frames) << " ms/frame ("
                          << frameBatches_.size() << " instance batches)\n";
                accumulated = 0.0;
                frames = 0;
                lastReport = now;
            }
        } else {
            landscape_.build(renderCamera.projection * renderCamera.view, glm::vec3{glm::inverse(renderCamera.view)[3]},
                             frameItems_, frameBatches_);
        }
        // Liquids: their surfaces for the fluid renderer, their drops'
        // shadows as instanced batches after the vegetation's.
        fluids_.build(frameFluids_);
        particles_.build(glm::vec3{glm::inverse(renderCamera.view)[3]});
        // The GPU liquid: what it reported since, and this frame's commands.
        fluids_.deliver(visualEngine_->takeLiquidResults());
        snapshot.liquid = fluids_.takeFrame();

        // Deep-copy the items and re-point each deformedVertices span into the
        // snapshot's own store (the sim worker rewrites the live deformed data
        // next frame). The store is grown to the exact total first, so it
        // never reallocates and the spans we set below stay valid. The bodies
        // of a crowd are megabytes and nothing else runs meanwhile, so the
        // copies are left to the skinning threads.
        const auto prefix = sceneItems.size();
        const auto revision = visualScene_.packetRevision();
        const bool cached = VisualScene::usePersistentPackets() && snapshot.packetRevision == revision &&
                            snapshot.indexedScenePrefix == prefix && snapshot.items.size() >= prefix;
        if (!cached)
            snapshot.items.assign(frameItems_.begin(), frameItems_.end());
        else {
            snapshot.items.resize(prefix);
            snapshot.items.insert(snapshot.items.end(), frameItems_.begin() + prefix, frameItems_.end());
            for (const std::size_t slot : visualScene_.liveDrawSlots())
                snapshot.items[slot] = frameItems_[slot];
        }
        snapshot.packetRevision = revision;
        const auto &live = visualScene_.liveDrawSlots();
        // Rigid cached packets contain neither a borrowed deformation span nor
        // frame-local stain commands. Terrain and live slots always refresh.
        const auto count = cached ? live.size() + frameItems_.size() - prefix : frameItems_.size();
        const auto index = [&](std::size_t i) {
            return !cached ? i : i < live.size() ? live[i] : prefix + (i - live.size());
        };
        std::size_t deformedTotal = 0, impactTotal = 0, jointTotal = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const auto &item = snapshot.items[index(i)];
            deformedTotal += item.deformedVertices.size();
            jointTotal += item.skinMatrices.size();
            impactTotal += item.stainImpacts.size();
        }
        // Never shrunk: a resize would clear what is about to be overwritten.
        if (snapshot.deformedStore.size() < deformedTotal)
            snapshot.deformedStore.resize(deformedTotal);
        if (snapshot.jointStore.size() < jointTotal)
            snapshot.jointStore.resize(jointTotal);
        std::size_t deformedUsed = 0, jointsUsed = 0;
        deformedCopies_.clear();
        snapshot.stainImpactStore.reserve(impactTotal);
        for (std::size_t i = 0; i < count; ++i) {
            auto &item = snapshot.items[index(i)];
            if (!item.skinMatrices.empty()) {
                glm::mat4 *const to = snapshot.jointStore.data() + jointsUsed;
                std::ranges::copy(item.skinMatrices, to);
                item.skinMatrices = std::span<const glm::mat4>{to, item.skinMatrices.size()};
                jointsUsed += item.skinMatrices.size();
            }
            if (!item.deformedVertices.empty()) {
                types::Vertex *const to = snapshot.deformedStore.data() + deformedUsed;
                deformedUsed += item.deformedVertices.size();
                // In pieces, so one large body does not hold up the rest.
                constexpr std::size_t kPiece = 4096;
                for (std::size_t at = 0; at < item.deformedVertices.size(); at += kPiece)
                    deformedCopies_.emplace_back(item.deformedVertices.subspan(
                        at, std::min(kPiece, item.deformedVertices.size() - at)), to + at);
                item.deformedVertices = std::span<const types::Vertex>{to, item.deformedVertices.size()};
            }
            if (!item.stainImpacts.empty()) {
                const auto offset = snapshot.stainImpactStore.size();
                snapshot.stainImpactStore.insert(snapshot.stainImpactStore.end(),
                                                 item.stainImpacts.begin(), item.stainImpacts.end());
                item.stainImpacts = std::span<const render::StainImpact>{
                    snapshot.stainImpactStore.data() + offset, item.stainImpacts.size()};
            }
        }

        const auto copyPieces = [this](const std::size_t begin, const std::size_t end) {
            for (std::size_t i = begin; i < end; ++i)
                std::ranges::copy(deformedCopies_[i].first, deformedCopies_[i].second);
        };
        if (auto *workers = animation_.workers(); workers != nullptr && deformedCopies_.size() > 1)
            workers->parallelFor(deformedCopies_.size(), copyPieces);
        else
            copyPieces(0, deformedCopies_.size());

        // Same for instance batches: copy the transforms the Landscape keeps
        // only until its next build into the snapshot's own store.
        //
        // Grass batches are the exception and are copied shallowly on purpose:
        // their transforms are empty and they borrow `grassClumps` (Landscape
        // tile storage) and `grassFrame` (Landscape::grassFrame_), both valid
        // only until the next landscape_.build. Deep-copying them would be
        // wasted work, since the renderer keys GPU residency by residentKey.
        // This is safe only because of the loop's ordering invariant:
        // submitFrame(S_{k-1}) -> joinSimJob -> gatherFrame(S_k), all on the
        // main thread, so landscape_.build for the next snapshot never runs
        // while a snapshot that borrows its storage is being drawn. Keep that
        // order if this loop is ever restructured.
        std::size_t transformTotal = 0;
        for (const render::InstanceBatch &batch : frameBatches_)
            transformTotal += batch.transforms.size();
        snapshot.transformStore.reserve(transformTotal);
        snapshot.batches.reserve(frameBatches_.size());
        for (render::InstanceBatch batch : frameBatches_) {
            if (!batch.transforms.empty()) {
                const std::size_t offset = snapshot.transformStore.size();
                snapshot.transformStore.insert(snapshot.transformStore.end(),
                                               batch.transforms.begin(), batch.transforms.end());
                batch.transforms = std::span<const glm::mat4>(
                    snapshot.transformStore.data() + offset, batch.transforms.size());
            }
            snapshot.batches.push_back(batch);
        }

        // The liquids' stains, into the snapshot's own store (the
        // FluidSystem rebuilds its lists next frame). Their particles stay
        // on the GPU.
        snapshot.fluids.clear();
        std::size_t stainTotal = 0;
        for (const render::FluidDraw &fluid : frameFluids_)
            stainTotal += fluid.stains.size();
        std::size_t segmentTotal = 0;
        for (const render::FluidDraw &fluid : frameFluids_)
            segmentTotal += fluid.threads.size() + fluid.trails.size();
        std::size_t cornerTotal = 0;
        for (const render::FluidDraw &fluid : frameFluids_) cornerTotal += fluid.sheets.size();
        snapshot.sheetStore.clear();
        snapshot.sheetStore.reserve(cornerTotal);
        snapshot.segmentStore.clear();
        snapshot.segmentStore.reserve(segmentTotal);
        const auto keepSegments = [&snapshot](const std::span<const render::FluidSegment> segments) {
            const std::size_t offset = snapshot.segmentStore.size();
            snapshot.segmentStore.insert(snapshot.segmentStore.end(), segments.begin(), segments.end());
            return std::span<const render::FluidSegment>(snapshot.segmentStore.data() + offset, segments.size());
        };
        snapshot.stainStore.clear();
        snapshot.stainStore.reserve(stainTotal);
        for (render::FluidDraw fluid : frameFluids_) {
            const std::size_t stainOffset = snapshot.stainStore.size();
            snapshot.stainStore.insert(snapshot.stainStore.end(), fluid.stains.begin(), fluid.stains.end());
            fluid.stains = std::span<const render::FluidStain>(snapshot.stainStore.data() + stainOffset,
                                                               fluid.stains.size());
            fluid.threads = keepSegments(fluid.threads);
            fluid.trails = keepSegments(fluid.trails);
            const std::size_t cornerOffset = snapshot.sheetStore.size();
            snapshot.sheetStore.insert(snapshot.sheetStore.end(), fluid.sheets.begin(), fluid.sheets.end());
            fluid.sheets = std::span<const render::FluidSheetVertex>(snapshot.sheetStore.data() + cornerOffset, fluid.sheets.size());
            snapshot.fluids.push_back(fluid);
        }

        snapshot.particles.assign(particles_.sprites().begin(), particles_.sprites().end());
        snapshot.ribbons.assign(particles_.ribbons().begin(), particles_.ribbons().end());
        const auto &sceneVignettes = visualScene_.vignettes();
        snapshot.vignettes.assign(sceneVignettes.begin(), sceneVignettes.end());
        snapshot.camera = renderCamera;
        snapshot.indexedScenePrefix = sceneItems.size();
        snapshot.spatialRevision = visualScene_.spatialRevision();
        snapshot.ambientColor = hasSky ? glm::vec3{0.0f} : ambientColor_;
        snapshot.post = post;
        snapshot.sky = sky;
        if (uiService != nullptr) {
            snapshot.ui = uiService->buildDrawData();   // deep copy (vectors)
            snapshot.hasUi = true;
            uiService->frameSubmitted();
        }
        snapshot.valid = true;
    }

    void Engine::submitFrame(const FrameSnapshot &snapshot) {
        if (!snapshot.valid)
            return;
        // Serialise against any script-driven GPU upload still running on the
        // sim worker; MoltenVK is not internally synchronised.
        std::scoped_lock lock(gpuMutex_);
        render::RenderFrame frame{
            .camera = snapshot.camera,
            .ambientColor = snapshot.ambientColor,
            .items = snapshot.items,
            .instanced = snapshot.batches,
            .fluids = snapshot.fluids,
            .particles = snapshot.particles,
            .ribbons = snapshot.ribbons,
            .liquid = snapshot.liquid ? &*snapshot.liquid : nullptr,
            .lights = snapshot.lights,
            .vignettes = snapshot.vignettes,
            .post = snapshot.post,
            .sky = snapshot.sky,
            .ui = snapshot.hasUi ? &snapshot.ui : nullptr,
            .indexedScenePrefix = snapshot.indexedScenePrefix,
            .spatialRevision = snapshot.spatialRevision,
        };
        visualEngine_->renderFrame(frame);
    }

    void Engine::updateUi(const float deltaSeconds, const bool interactive) {
        auto *ui = getService<UiService>();
        if (ui == nullptr)
            return;
        // UI pixels are window points (what the cursor reports); the content
        // scale is framebuffer pixels per point (2 on a Retina display). In the
        // overlapped loop this runs on the sim worker, which must not call
        // GLFW, so it reads the geometry the main thread captured this frame.
        int windowWidth = 0;
        int windowHeight = 0;
        int framebufferWidth = 0;
        std::optional<vk::Extent2D> viewport;
        if (deferWindowQueries_) {
            windowWidth = capturedWindowWidth_;
            windowHeight = capturedWindowHeight_;
            framebufferWidth = capturedFramebufferWidth_;
            viewport = capturedViewport_;
        } else {
            if (window_) {
                glfwGetWindowSize(window_->nativeHandle(), &windowWidth, &windowHeight);
                framebufferWidth = window_->framebufferSize().first;
            }
            viewport = visualEngine_->getViewportExtent();
        }
        float scale = 1.0f;
        if (windowWidth > 0 && framebufferWidth > 0)
            scale = static_cast<float>(framebufferWidth) / static_cast<float>(windowWidth);
        glm::vec2 surface{static_cast<float>(std::max(windowWidth, 0)), static_cast<float>(std::max(windowHeight, 0))};
        // Offscreen (editor viewport): the UI fills the viewport image. The
        // cursor is in window space there, so the pointer is left out.
        if (viewport)
            surface = glm::vec2{static_cast<float>(viewport->width), static_cast<float>(viewport->height)} / scale;
        ui->setSurface(surface, scale);
        if (auto *shell = getService<ShellService>()) {
            const auto scene = deferWindowQueries_ ? capturedSceneExtent_ : visualEngine_->sceneExtent();
            shell->setScenePixels(scene.width, scene.height);
        }
        const bool f9 = getService<InputService>() != nullptr && getService<InputService>()->wasKeyPressed(input::KeyCode::F9);

        if (!interactive || !inputDevice_) {
            if (auto *shell = getService<ShellService>()) shell->update(deltaSeconds, UiInputFrame{}, f9);
            ui->layout();
            if (inputDevice_) inputDevice_->setPointerSunk(false);
            return;
        }
        UiInputFrame frame;
        const input::WindowMkbInput &mouse = window_->input();
        // A locked cursor belongs to the game.
        frame.pointerPresent = !viewport && !inputDevice_->mouseSuspended() &&
                               inputDevice_->mouseBehavior() == input::MouseBehavior::Default;
        if (frame.pointerPresent) {
            frame.pointer = mouse.getMousePosition();
            frame.buttons = {mouse.isMouseButtonDown(GLFW_MOUSE_BUTTON_LEFT),
                             mouse.isMouseButtonDown(GLFW_MOUSE_BUTTON_RIGHT),
                             mouse.isMouseButtonDown(GLFW_MOUSE_BUTTON_MIDDLE)};
            frame.scroll = inputDevice_->takeUiScroll();
        }
        if (ui->capturesKeyboard()) {
            frame.text = mouse.typedText();
            for (const int key : mouse.repeatedKeys()) {
                switch (static_cast<input::KeyCode>(key)) {
                case input::KeyCode::Backspace:
                case input::KeyCode::Delete:
                case input::KeyCode::Left:
                case input::KeyCode::Right:
                case input::KeyCode::Home:
                case input::KeyCode::End:
                case input::KeyCode::Return:
                case input::KeyCode::KeypadEnter:
                case input::KeyCode::Escape:
                    frame.editKeys.push_back(static_cast<input::KeyCode>(key));
                    break;
                default:
                    break;
                }
            }
        }
        if (auto *shell = getService<ShellService>()) shell->update(deltaSeconds, frame, f9);
        ui->update(deltaSeconds, frame);
        inputDevice_->setPointerSunk(ui->sinksPointer());
    }
}
