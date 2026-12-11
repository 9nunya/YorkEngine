#include "engine/core/engine.hxx"
#include "engine/net/crypto.hxx"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <thread>
#include <utility>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

#include <glm/gtx/quaternion.hpp>

#include "assets/gltf_importer.hxx"
#include "assets/obj_importer.hxx"
#include "engine/animation/animation_document.hxx"
#include "engine/audio/audio_assets.hxx"
#include "engine/project/asset_database.hxx"
#include "engine/render/mesh_part_instance.hxx"
#include "engine/pack/cooked_assets.hxx"
#include "engine/render/graphics_service.hxx"
#include "engine/ui/gui_object.hxx"
#include "engine/ui/shell_service.hxx"
#include "engine/render/primitive_meshes.hxx"
#include "engine/scene/scene_document.hxx"

namespace york::engine {
    namespace {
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

    Engine::Engine(EngineConfig config)
        : window_{config.headless ? nullptr
                      : std::make_unique<platform::Window>(config.windowWidth, config.windowHeight,
                                                           config.windowTitle, config.windowVisible)},
          visualEngine_{config.headless ? nullptr : std::make_unique<render::VisualEngine>(*window_)},
          visualScene_{world_},
          animation_{world_},
          environment_{world_},
          landscape_{world_},
          simulation_{world_},
          fluids_{world_, simulation_},
          inputDevice_{config.headless ? nullptr
                           : std::make_unique<input::WindowInputDevice>(window_->input(), window_->gamepad())},
          scripting_{std::make_unique<LuauRuntime>(world_, simulation_, config.scriptExecutionBudget)},
          headless_{config.headless},
          moduleRoot_{config.moduleRoot},
          ambientColor_{config.ambientColor} {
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

        // A headless Engine (dedicated server) has no input, window or UI:
        // those globals are simply absent from Luau.
        if (!headless_) {
            addService<InputService>(*inputDevice_);
            addService<WindowService>(*window_);
        }
        auto &audio = addService<AudioService>(world_, AudioConfig{
            .backend = (config.windowVisible && !config.headless) ? config.audioBackend : AudioBackend::Null});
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
        if (!headless_) addService<UiService>(world_);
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
        autoRenderScale_ = config.renderScale <= 0.0f;
        if (!config.graphicsPreset.empty() && graphics_->applyPreset(config.graphicsPreset)) {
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
            seed.depthOfField = !lightPost;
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

        // Give the simulation a sensible worker count out of the box; hosts
        // (york-player) and tests may still override it after construction.
        physics::SimulationSettings simulationSettings = simulation_.settings();
        simulationSettings.workerCount = defaultPhysicsWorkerCount();
        simulation_.setSettings(simulationSettings);
    }

    void Engine::applyGraphicsChanges() {
        if (graphics_ == nullptr || !visualEngine_)
            return;
        GraphicsSettings settings;
        if (!graphics_->consumeChange(settings))
            return;
        float renderScale = settings.renderScale;
        if (renderScale <= 0.0f) {
            // Auto: render at the window's size in points, not its backing
            // pixels; the tonemap upscales to the Retina framebuffer.
            int pointsWidth = 0, pointsHeight = 0;
            if (GLFWwindow *native = window_->nativeHandle())
                glfwGetWindowSize(native, &pointsWidth, &pointsHeight);
            const auto [pixelsWidth, pixelsHeight] = window_->framebufferSize();
            // 90% of one pixel per point: the tonemap's linear upscale hides
            // the difference, and it keeps the GPU clear of a 120 Hz budget.
            renderScale = pixelsWidth > 0 && pointsWidth > 0
                ? 0.9f * static_cast<float>(pointsWidth) / static_cast<float>(pixelsWidth) : 1.0f;
        }
        if (std::getenv("YORK_FRAME_TIMING"))
            std::cerr << "[frame] graphics preset " << settings.preset << " render scale " << renderScale << '\n';
        // YORK_RENDER_SCALE, YORK_SHADOW_SIZE, YORK_FOLIAGE_SCALE and
        // YORK_TERRAIN_DETAIL still override these inside the renderer.
        visualEngine_->setRenderScale(renderScale);
        visualEngine_->setShadowMapSize(settings.shadowResolution);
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
        scripting_->setPropertyContext(propertyContext());
    }

    void Engine::resetScripting() {
        pendingScene_.reset();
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
        sceneProject_ = std::move(project);
    }

    void Engine::requestScene(std::string_view name) {
        if (name.empty() || !std::all_of(name.begin(), name.end(), [](unsigned char c) {
                return std::isalnum(c) || c == ' ' || c == '_' || c == '-';
            }))
            throw std::invalid_argument("scene name must use letters, digits, spaces, - or _");
        std::string bytes;
        if (pack_) {
            const std::string *entry = pack_->find(std::string{pack::kScenePrefix} + std::string{name});
            if (!entry) throw std::runtime_error("scene not found: " + std::string{name});
            bytes = *entry;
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
        pendingScene_ = std::make_pair(std::string{name}, std::move(bytes));
    }

    void Engine::applyRequestedScene() {
        if (!pendingScene_) return;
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
        } catch (const std::exception &error) {
            const std::string message = "cannot load scene " + request.first + ": " + error.what();
            reportDiagnostic(message);
        }
    }

    std::string Engine::startProject(const Project &project, const StartOptions options) {
        initialize();
        setSceneProject(project);
        auto database = std::make_shared<AssetDatabase>(project);
        setAssetLocator([database, project](std::string_view assetId) -> std::optional<std::filesystem::path> {
            const auto source = database->locate(assetId);
            if (!source)
                return std::nullopt;
            return project.resolve(*source);
        });
        if (project.startupScene && options.loadScene)
            for (const std::string &warning : loadScene(project.resolve(*project.startupScene)))
                std::cerr << "scene: " << warning << '\n';
        scripting_->setStrictNet(project.strictNet);
        if (!options.runEntryScript)
            return beginNetwork();
        const std::string source = ProjectManager::readEntryScript(project);
        const std::filesystem::path sourceRoot = project.resolve("src");
        const std::filesystem::path entry = project.resolve(project.entryScript);
        const std::string name = entry.lexically_relative(sourceRoot).generic_string();
        std::string failure = scripting_->execute(source, name.empty() || name.starts_with("..")
                                                              ? project.entryScript.generic_string() : name);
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
        return &instance == observer_ || &instance == defaultCamera_;
    }

    reflection::PropertyContext Engine::propertyContext() {
        // These resolve lazily, uploading a mesh to the GPU on first use. A
        // script setting MeshAsset runs on the sim worker in the overlapped
        // loop, so the upload is serialised against renderFrame on the main
        // thread; the lock is uncontended on the main thread.
        return {
            .simulation = &simulation_,
            .resolveMesh = [this](std::string_view assetKey) {
                std::scoped_lock lock(gpuMutex_);
                return meshForAsset(assetKey);
            },
            .resolveSkin = [this](std::string_view assetKey) {
                std::scoped_lock lock(gpuMutex_);
                return skinForAsset(assetKey);
            },
            .resolveMeshBounds = [this](std::string_view assetKey) {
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
        if (auto *audio = getService<AudioService>())
            audio->setAssetProvider(audio::packProvider(pack_));
        if (auto *ui = getService<UiService>())
            ui->setAssetProvider([pack = pack_](std::string_view assetId) -> std::optional<std::string> {
                if (const std::string *bytes = pack->find(std::string{pack::kImagePrefix} + std::string{assetId}))
                    return *bytes;
                if (const std::string *bytes = pack->find(std::string{pack::kFontPrefix} + std::string{assetId}))
                    return *bytes;
                return std::nullopt;
            });
        if (visualEngine_) visualEngine_->setShaderProvider([pack = pack_](std::string_view name) -> std::optional<std::vector<uint32_t>> {
            const std::string *words = pack->find(std::string{pack::kShaderPrefix} + std::string{name});
            if (words == nullptr)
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
        const std::string *metaBytes = pack_->find(pack::kMetaEntry);
        if (metaBytes == nullptr)
            return "the game data has no manifest";
        const pack::GameMeta meta = pack::decodeMeta(*metaBytes);

        auto pack = pack_;
        scripting_->setBytecodeProvider([pack](std::string_view module) -> std::optional<std::string> {
            if (const std::string *data = pack->find(std::string{pack::kLuauPrefix} + std::string{module}))
                return *data;
            return std::nullopt;
        });
        setCookedMeshProvider([pack](std::string_view id) -> std::optional<std::string> {
            if (const std::string *data = pack->find(std::string{pack::kMeshPrefix} + std::string{id}))
                return *data;
            return std::nullopt;
        });

        if (!meta.startupScene.empty()) {
            const std::string *sceneBytes = pack_->find(meta.startupScene);
            if (sceneBytes == nullptr)
                return "the startup scene is missing from the game data";
            const reflection::PropertyContext context = propertyContext();
            auto parsed = scene::parse(*sceneBytes, context);
            scene::replaceWorldContent(world_, std::move(parsed), context,
                                       [this](const Instance &instance) { return isEngineOwned(instance); });
        }
        const std::string *entry = pack_->find(std::string{pack::kLuauPrefix} + meta.entryModule);
        if (entry == nullptr)
            return "the entry script is missing from the game data";
        scripting_->setStrictNet(meta.strictNet);
        std::string failure = scripting_->executeBytecode(*entry, meta.entryModule);
        return failure.empty() ? beginNetwork() : failure;
    }

    std::optional<types::VisualAssetBundle> Engine::loadBundle(const std::string_view assetId) {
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
        const std::string extension = source->extension().string();
        if (extension == ".gltf" || extension == ".glb")
            return assets::GltfImporter{}.load(*source);
        if (extension == ".obj")
            return assets::ObjImporter{}.load(*source);
        if (isAnimationDocumentPath(source->string())) {
            std::ifstream file{*source, std::ios::binary};
            if (!file)
                throw std::runtime_error("cannot read animation: " + source->generic_string());
            const std::string text{std::istreambuf_iterator<char>{file}, {}};
            types::VisualAssetBundle bundle;
            bundle.name = source->stem().string();
            bundle.animations.push_back(parseAnimationDocument(text));
            return bundle;
        }
        return std::nullopt;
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
            result[object.meshIndex] = std::move(source);
        }
        return result;
    }

    const Engine::ImportedModel *Engine::importedModel(const std::string_view assetId) {
        if (const auto found = meshAssets_.find(assetId); found != meshAssets_.end())
            return &found->second;
        if (!initialized_)
            return nullptr;
        auto bundle = loadBundle(assetId);
        if (!bundle)
            return nullptr;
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
        model.meshes = uploadVisual(*bundle).meshes;
        model.objects = bundle->objects;
        model.skins.resize(model.meshes.size());
        // The same import also feeds the clip cache, so a character file is
        // read once for its mesh and its animations.
        if (!clipAssets_.contains(assetId)) {
            std::vector<std::shared_ptr<const AnimationClip>> clips;
            for (types::AnimationClipData &clip : bundle->animations)
                clips.push_back(std::make_shared<const AnimationClip>(std::move(clip)));
            clipAssets_.emplace(std::string{assetId}, std::move(clips));
        }
        return &meshAssets_.emplace(std::string{assetId}, std::move(model)).first->second;
    }

    const std::vector<std::shared_ptr<const AnimationClip>> *Engine::importedClips(const std::string_view assetId) {
        if (const auto found = clipAssets_.find(assetId); found != clipAssets_.end())
            return &found->second;
        auto bundle = loadBundle(assetId);
        if (!bundle)
            return nullptr;
        std::vector<std::shared_ptr<const AnimationClip>> clips;
        clips.reserve(bundle->animations.size());
        for (types::AnimationClipData &clip : bundle->animations)
            clips.push_back(std::make_shared<const AnimationClip>(std::move(clip)));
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

    std::shared_ptr<const MotionDatabase> Engine::motionDatabase(const std::string_view assetId) {
        if (const auto found = motionDatabases_.find(assetId); found != motionDatabases_.end())
            return found->second;
        std::optional<std::string> bytes;
        if (pack_) {
            if (const std::string *data = pack_->find(std::string{pack::kMotionPrefix} + std::string{assetId}))
                bytes = *data;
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
        motionDatabases_.emplace(std::string{assetId}, database);
        return database;
    }

    void Engine::forgetMotionDatabase(const std::string_view assetId) {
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

    std::size_t Engine::reloadMeshAsset(const std::string_view assetId) {
        if (const auto found = meshAssets_.find(assetId); found != meshAssets_.end())
            meshAssets_.erase(found);
        // Clips reload with the file too; tracks already loaded keep the
        // clip they were made from.
        if (const auto found = clipAssets_.find(assetId); found != clipAssets_.end())
            clipAssets_.erase(found);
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
        // a run loop is unwinding (the jthread's own stop_token is not wired to
        // our wait predicate, so it must be stopped explicitly).
        stopSimWorker();
        defaultCameraDestroyingConnection_.disconnect();
    }

    void Engine::initialize() {
        if (initialized_)
            return;
        if (visualEngine_) visualEngine_->initialize();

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
        fluids_.setDropMesh(handles.meshes.at(2));

        // Generate and upload the built-in procedural materials once, then hand
        // the World their directory so scripts can set part.Material by name.
        const render::SceneAssetHandles materialHandles = uploadVisual(buildMaterialBundle());
        materials_.bind(materialHandles.materials);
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
                const ImportedModel *model = importedModel(assetId);
                if (model == nullptr)
                    return std::nullopt;
                Landscape::ModelData data{.meshes = model->meshes, .objects = model->objects};
                for (const LocalBounds &bounds : model->bounds)
                    data.bounds.emplace_back(bounds.min, bounds.max);
                return data;
            });
    }

    void Engine::run(UpdateFunction update) {
        initialize();
        if (headless_) {
            runHeadless(update);
            return;
        }
        // Kill switch: the exact pre-overlap loop, for A/B comparison and as a
        // fallback if the overlapped path ever misbehaves on a platform.
        if (const char *serial = std::getenv("YORK_SERIAL_FRAME"); serial != nullptr && serial[0] == '1') {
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
        startSimWorker();

        auto previous = std::chrono::steady_clock::now();
        bool haveSnapshot = false;
        int gatherSlot = 0;
        int framesRun = 0;
        while (!quitRequested() && (frameLimit_ <= 0 || framesRun++ < frameLimit_)) {
            // All GLFW and window-system work stays on the main thread here.
            platform::Window::pollEvents();
            if (windowService != nullptr)
                windowService->runMainThreadWork();   // apply queued window changes, refresh the getter cache
            captureWindowGeometry();                  // feed updateUi, which runs on the worker
            if (quitRequested())
                break;

            const auto now = std::chrono::steady_clock::now();
            const float deltaSeconds =
                std::chrono::duration<float>(now - previous).count();
            previous = now;

            // Input is sampled on the main thread, before the job that reads it.
            if (auto *input = getService<InputService>()) input->update(deltaSeconds);

            // Simulate frame k on the worker; render the previous snapshot now.
            launchSimJob([this, update, deltaSeconds] {
                if (update)
                    update(deltaSeconds);
                step(deltaSeconds, {.updateInput = false});
            });
            if (haveSnapshot)
                submitFrame(snapshots_[1 - gatherSlot]);
            joinSimJob();

            // The world is now the post-frame-k state; snapshot it for the next
            // iteration's submit (the other slot stays readable for this one).
            gatherFrame(snapshots_[gatherSlot]);
            haveSnapshot = true;
            gatherSlot = 1 - gatherSlot;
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
            platform::Window::pollEvents();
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
        }
    }

    void Engine::startSimWorker() {
        simWorkerStop_ = false;
        simJobReady_ = false;
        simJobDone_ = true;
        simWorker_ = std::jthread([this] {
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
            const auto [framebufferWidth, framebufferHeight] = window_->framebufferSize();
            width = static_cast<std::uint32_t>(std::max(framebufferWidth, 1));
            height = static_cast<std::uint32_t>(std::max(framebufferHeight, 1));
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
    }

    void Engine::step(const float deltaSeconds, const StepOptions options) {
        initialize();
        if (network_ != nullptr && network_->running())
            network_->update(clockNow());
        if (options.updateInput)
            if (auto *input = getService<InputService>()) input->update(deltaSeconds);
        // A client does not simulate the server's world; it shows what it is sent, and runs only what it owns.
        if (options.simulate && (netConfig_.role != NetworkService::Role::Client || (network_ != nullptr && network_->ownsAnything())))
            simulation_.advance(deltaSeconds);
        if (options.runScripts)
            scripting_->heartbeat(deltaSeconds);
        // After Heartbeat so a track a script plays this frame poses this
        // frame. Slow motion slows animation with physics; Edit and Pause
        // hold every pose.
        if (options.simulate || options.runScripts) {
            animation_.update(deltaSeconds * simulation_.timeScale());
            // The day clock, cloud drift and gusts run with the game too.
            environment_.update(deltaSeconds * simulation_.timeScale());
            // Animated poses are final for this frame; scripts may now correct
            // them (foot IK, look-at) without the Animators overwriting it.
            if (options.runScripts)
                scripting_->preRender(deltaSeconds * simulation_.timeScale());
        }
        for (const auto &diagnostic : animation_.takeDiagnostics()) {
            reportDiagnostic(diagnostic);
        }
        if (auto *audio = getService<AudioService>()) {
            // Editor Edit mode and Pause hold the sound still too.
            audio->setSuspended(!options.simulate && !options.runScripts);
            audio->update(deltaSeconds);
        }
        // After the scripts' Heartbeat, so this frame's UI changes are laid
        // out (AbsoluteSize) before rendering; UI events fire from here.
        updateUi(deltaSeconds, options.runScripts);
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
        const auto [width, height] = window_->framebufferSize();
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
        frameItems_.assign(sceneItems.begin(), sceneItems.end());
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
        fluids_.build(frameBatches_, frameFluids_);
        render::RenderFrame frame{
            .camera = renderCamera,
            .ambientColor = hasSky ? glm::vec3{0.0f} : ambientColor_,
            .items = frameItems_,
            .instanced = frameBatches_,
            .fluids = frameFluids_,
            .lights = frameLights_,
            .vignettes = visualScene_.vignettes(),
            .post = post,
            .sky = sky,
            .ui = uiService != nullptr ? &uiService->buildDrawData() : nullptr,
        };
        visualEngine_->renderFrame(frame);
        if (uiService != nullptr) uiService->frameSubmitted();
    }

    void Engine::gatherFrame(FrameSnapshot &snapshot) {
        // The data half of renderWorld, run on the main thread after the sim
        // job joins: everything the renderer reads is copied into Engine-owned
        // storage so submitFrame can run concurrently with the next sim job.
        snapshot.valid = false;
        snapshot.hasUi = false;
        snapshot.items.clear();
        snapshot.deformedStore.clear();
        snapshot.batches.clear();
        snapshot.transformStore.clear();
        snapshot.lights.clear();
        snapshot.vignettes.clear();

        const CameraInstance *camera = observer_ != nullptr ? observer_->currentCamera() : nullptr;
        applyGraphicsChanges();
        const bool hasCamera = camera != nullptr && !camera->isDestroyed();
        const auto [width, height] = window_->framebufferSize();
        if (width <= 0 || height <= 0)
            return;   // zero-size target: nothing to submit this frame (matches renderWorld)
        auto *uiService = getService<UiService>();
        if (!hasCamera) {
            // Standalone player with no camera keeps the last image (skip). An
            // offscreen host still draws its overlay over an empty scene.
            if (visualEngine_->getViewportExtent()) {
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
        animation_.prepareRender(camera->worldPFrame().position);
        const auto &sceneLights = visualScene_.lights();
        snapshot.lights.assign(sceneLights.begin(), sceneLights.end());
        render::SkySettings sky;
        const bool hasSky = environment_.apply(sky, snapshot.lights);
        render::PostProcessSettings post;
        environment_.applyPost(post);
        if (graphics_ != nullptr) graphics_->constrain(post);
        const render::RenderCamera renderCamera = camera->renderCamera(aspect);

        const auto &sceneItems = visualScene_.renderItems();
        frameItems_.assign(sceneItems.begin(), sceneItems.end());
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
        fluids_.build(frameBatches_, frameFluids_);

        // Deep-copy the items and re-point each deformedVertices span into the
        // snapshot's own store (the sim worker rewrites the live deformed data
        // next frame). The store is reserved to the exact total first, so it
        // never reallocates and the spans we set below stay valid.
        std::size_t deformedTotal = 0;
        for (const render::RenderItem &item : frameItems_)
            deformedTotal += item.deformedVertices.size();
        snapshot.deformedStore.reserve(deformedTotal);
        snapshot.items.reserve(frameItems_.size());
        for (render::RenderItem item : frameItems_) {
            if (!item.deformedVertices.empty()) {
                const std::size_t offset = snapshot.deformedStore.size();
                snapshot.deformedStore.insert(snapshot.deformedStore.end(),
                                              item.deformedVertices.begin(), item.deformedVertices.end());
                item.deformedVertices = std::span<const types::Vertex>(
                    snapshot.deformedStore.data() + offset, item.deformedVertices.size());
            }
            snapshot.items.push_back(item);
        }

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

        // The liquids' particles, into the snapshot's own store (the
        // FluidSystem rebuilds its lists next frame).
        std::size_t particleTotal = 0;
        for (const render::FluidDraw &fluid : frameFluids_)
            particleTotal += fluid.particles.size();
        snapshot.particleStore.clear();
        snapshot.particleStore.reserve(particleTotal);
        snapshot.fluids.clear();
        std::size_t stainTotal = 0;
        for (const render::FluidDraw &fluid : frameFluids_)
            stainTotal += fluid.stains.size();
        snapshot.stainStore.clear();
        snapshot.stainStore.reserve(stainTotal);
        for (render::FluidDraw fluid : frameFluids_) {
            const std::size_t offset = snapshot.particleStore.size();
            snapshot.particleStore.insert(snapshot.particleStore.end(), fluid.particles.begin(), fluid.particles.end());
            fluid.particles = std::span<const render::FluidParticle>(snapshot.particleStore.data() + offset,
                                                                     fluid.particles.size());
            const std::size_t stainOffset = snapshot.stainStore.size();
            snapshot.stainStore.insert(snapshot.stainStore.end(), fluid.stains.begin(), fluid.stains.end());
            fluid.stains = std::span<const render::FluidStain>(snapshot.stainStore.data() + stainOffset,
                                                               fluid.stains.size());
            snapshot.fluids.push_back(fluid);
        }

        const auto &sceneVignettes = visualScene_.vignettes();
        snapshot.vignettes.assign(sceneVignettes.begin(), sceneVignettes.end());
        snapshot.camera = renderCamera;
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
            .lights = snapshot.lights,
            .vignettes = snapshot.vignettes,
            .post = snapshot.post,
            .sky = snapshot.sky,
            .ui = snapshot.hasUi ? &snapshot.ui : nullptr,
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
            glfwGetWindowSize(window_->nativeHandle(), &windowWidth, &windowHeight);
            framebufferWidth = window_->framebufferSize().first;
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
        const bool f9 = getService<InputService>() != nullptr && getService<InputService>()->wasKeyPressed(input::KeyCode::F9);

        if (!interactive) {
            if (auto *shell = getService<ShellService>()) shell->update(deltaSeconds, UiInputFrame{}, f9);
            ui->layout();
            inputDevice_->setPointerSunk(false);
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
