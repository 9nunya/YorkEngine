#ifndef YORK_ENGINE_ENGINE_HXX
#define YORK_ENGINE_ENGINE_HXX

#include <array>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <stdexcept>
#include <atomic>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <glm/glm.hpp>

#include "engine/animation/animation_clip.hxx"
#include "engine/animation/animation_system.hxx"
#include "engine/animation/motion_database.hxx"
#include "engine/animation/skeleton.hxx"
#include "engine/audio/audio_service.hxx"
#include "engine/core/observer_instance.hxx"
#include "engine/core/service.hxx"
#include "engine/core/world/world.hxx"
#include "engine/filesystem/file_system_service.hxx"
#include "engine/fluid/fluid_system.hxx"
#include "engine/input/input_service.hxx"
#include "engine/input/window_input_device.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/pack/game_pack.hxx"
#include "engine/project/project.hxx"
#include "engine/reflection/reflection.hxx"
#include "engine/render/base_part.hxx"
#include "engine/render/camera_instance.hxx"
#include "engine/render/environment.hxx"
#include "engine/render/graphics_service.hxx"
#include "engine/render/landscape.hxx"
#include "engine/render/material_library.hxx"
#include "engine/render/pbr_material_store.hxx"
#include "engine/render/visual_scene.hxx"
#include "engine/scripting/luau_runtime.hxx"
#include "engine/diagnostics/debug_log.hxx"
#include "engine/net/network_service.hxx"
#include "engine/ui/ui_service.hxx"
#include "engine/window/window_service.hxx"
#include "platform/window.hxx"
#include "render/render_frame.hxx"
#include "render/visual_engine.hxx"
#include "types/scene_data.hxx"
#include "types/ui_draw.hxx"
#include "types/vertex.hxx"

namespace york::engine {
    class GraphicsService;

    struct EngineConfig {
        int windowWidth{1280};
        int windowHeight{720};
        std::string windowTitle{"YorkEngine"};
        glm::vec3 ambientColor{0.08f, 0.08f, 0.08f};
        // When set, project Luau modules can use require() below this directory.
        std::filesystem::path moduleRoot;
        // Packaged hosts provide their own shader directory; empty uses the development default.
        std::filesystem::path shaderDirectory;
        // Optional sandbox root for game.FileSystem. Empty disables script file access.
        std::filesystem::path fileSystemRoot;
        // False for automated runs (editor smoke test): a real swapchain,
        // nothing on screen.
        bool windowVisible{true};
        // Where sound goes. An invisible window means an automated run, which
        // is always silent whatever this says.
        AudioBackend audioBackend{AudioBackend::Auto};
        // Per-script Luau wall-clock limit. Interactive games may need a
        // longer allowance while constructing physics-heavy scenes.
        std::chrono::milliseconds scriptExecutionBudget{100};
        // Internal scene render resolution as a fraction of the window
        // framebuffer (1.0 = native). Lower values trade sharpness for a large
        // GPU saving in fill-bound scenes; the UI stays crisp. YORK_RENDER_SCALE
        // overrides it at runtime. 0 = auto: 90% of one rendered pixel per
        // window point (0.45 on a 2x Retina screen, 0.9 on a 1x screen).
        float renderScale{1.0f};
        // Global multiplier on Forest LOD/billboard distances (1.0 = authored).
        // Below 1 pulls tree LODs in, cutting the geometry-bound tree cost.
        // YORK_FOLIAGE_SCALE overrides it at runtime.
        float foliageLodScale{1.0f};
        // Global multiplier on terrain mesh density (1.0 = authored Resolution).
        // Below 1 rebuilds the terrain on a coarser grid, cutting the
        // geometry-bound terrain cost. YORK_TERRAIN_DETAIL overrides it.
        float terrainDetailScale{1.0f};
        // Shadow atlas edge in texels (0 = the renderer's 4096). YORK_SHADOW_SIZE overrides.
        unsigned shadowMapSize{0};
        // Drop the costliest lens effects (motion blur, depth-of-field blur)
        // whatever the scene asks for; bloom, AO and exposure stay.
        // YORK_FULL_POST=1 keeps them.
        bool lightPostEffects{false};
        // A GraphicsService preset to start from ("Low", "Medium", "High",
        // "Ultra"). Empty seeds the service from the knobs above with
        // anti-aliasing off.
        std::string graphicsPreset;
        // No window, GPU, audio device or input: a dedicated server. The
        // World, physics, animation and Luau run as usual; run() paces itself
        // at headlessTickRate and returns when requestQuit() is called.
        bool headless{false};
        double headlessTickRate{60.0};
        // Networking. Standalone (the default): the server and the player share this process
        // and no socket is opened. Server: no local player. Host: serves and plays. Client:
        // joins `netServer` ("host:port") with no authority.
        NetworkService::Role netRole{NetworkService::Role::Standalone};
        std::uint16_t netPort{net::kDefaultGamePort};
        std::string netServer;
        // Client: the server's public key (64 hex digits). A server presenting any other key is refused.
        std::string netPinKey;
        // Server/Host: file holding this server's secret key, created on first use, so its public key stays
        // the same across restarts and clients can pin it. Empty = a fresh identity every run.
        std::string netKeyFile;
        std::string playerName{"Player"};
        unsigned maxPlayers{16};
        // Distance streaming of the replicated World (see Replicator); off = everything replicates.
        bool netStreaming{false};
        float netStreamRadius{300.0f};
        // The engine's own interfaces (F9 debug panel, kick and error notices). On for the
        // player and `york run`; off for the editor, which has its own.
        bool shellUi{false};
    };

    // Command-line networking flags shared by york and york-player:
    //   --host [port]    serve and play (listen server)     --dedicated    serve only, no player
    //   --join host[:p]  join a server as a client          --name NAME    the player's name
    // Returns how many arguments argv[i] (and its value) used, 0 if it is not one of these.
    [[nodiscard]] int parseNetworkFlag(EngineConfig &config, int argc, char **argv, int i);

    // Physics worker count the Engine (and york-player) default to: the
    // machine's performance-core count, capped at 4 (past which the M1 Pro's
    // schedule spills onto the efficiency cores and spikes). YORK_PHYSICS_WORKERS
    // overrides it outright. Tests and tools that pass an explicit workerCount
    // bypass this entirely, so their determinism is unaffected.
    [[nodiscard]] unsigned defaultPhysicsWorkerCount();

    // What one host-driven frame advances (editor Play / Run / Pause / Edit).
    struct StepOptions {
        bool updateInput{true};
        bool simulate{true};
        bool runScripts{true};
    };

    // Where engines whose config names no shaderDirectory read their GLSL
    // (default: the source tree's visual/shaders). An installed `york` points
    // it at the shaders it carries inside itself.
    void setDefaultShaderDirectory(std::filesystem::path directory);
    [[nodiscard]] std::filesystem::path defaultShaderDirectory();

    // What startProject runs (the test runner boots a project partway).
    struct StartOptions {
        // The manifest's startup scene, if it names one.
        bool loadScene{true};
        // The entry script (src/main.luau). Without it the network still
        // starts, with no game packets declared.
        bool runEntryScript{true};
    };

    class Engine {
    public:
        using UpdateFunction = std::function<void(float deltaSeconds)>;
        // Maps a stable asset ID to its source file (the project's asset
        // database); nullopt for an unknown ID.
        using AssetLocator = std::function<std::optional<std::filesystem::path>(std::string_view assetId)>;

        explicit Engine(EngineConfig config = {});
        ~Engine();

        Engine(const Engine &) = delete;
        Engine &operator=(const Engine &) = delete;

        void initialize();
        // Engine owns event polling, timing, and rendering. The optional update
        // callback is the game layer's per-frame entry point.
        void run(UpdateFunction update = {});
        // Benchmarks: run() returns after this many frames (0 = until the
        // window closes), so a hidden-window run measures the real loop.
        void setFrameLimit(int frames) noexcept { frameLimit_ = frames; }

        // Host-driven frame (D4: the editor owns the loop). The host polls
        // events itself, then calls step() and render() once per frame.
        void step(float deltaSeconds, StepOptions options = {});
        // Renders the World from the Observer's camera, or from `camera` when
        // given (the editor's own camera, which is not part of the World).
        void render(const CameraInstance *camera = nullptr);
        // Renders one frame of the World from `camera` (null = the current
        // camera) into an offscreen width x height target (0 = the window's
        // framebuffer size) and reads it back as RGBA. The window's own view
        // and the anti-aliasing history are restored afterwards. Main thread
        // only; scripts reach it through game.Graphics:Capture, which routes
        // a call made on the simulation worker to the main thread. Throws on
        // a headless Engine.
        [[nodiscard]] CameraCapture captureCamera(const CameraInstance *camera, std::uint32_t width = 0,
                                                  std::uint32_t height = 0, bool includeUi = false);

        // Points the Engine at another project without recreating the window
        // (editor Open / Close Project): new require() root and FileSystem
        // sandbox, a fresh VM, and an empty authored World. Empty paths
        // disable module loading / script file access.
        void configureProject(std::filesystem::path moduleRoot, std::filesystem::path fileSystemRoot);
        // Destroys every authored World child (engine-owned ones stay).
        void clearWorld();

        // Replace-loads a .yorkscene under the World (F3 SceneService
        // startup). Throws, leaving the World untouched, if the file is bad.
        // Returns load warnings (unknown properties, dangling references).
        std::vector<std::string> loadScene(const std::filesystem::path &file);
        // Makes saved scenes in this project available to game.SceneService.
        void setSceneProject(Project project);
        [[nodiscard]] std::size_t sceneRevision() const noexcept { return sceneRevision_; }
        // Player startup: project asset lookup, the startup scene if one is
        // set, then the entry script. Returns the script diagnostic (empty
        // on success). The script runs as "<path below src/>".
        [[nodiscard]] std::string startProject(const Project &project, StartOptions options = {});
        // The clock (seconds) the network layer reads for its timeouts,
        // resends and replication rate; real time when unset. The test
        // runner points it at simulated time, so a run faster than real
        // time still sees a network that keeps pace with the game.
        void setClock(std::function<double()> clock) { clock_ = std::move(clock); }

        // Packed game (F5). setPack must run before initialize() so the
        // compiled SPIR-V is used instead of the GLSL path. startPackedGame
        // then loads the startup scene and runs the entry bytecode. The game
        // reads no project files and needs no shader or Luau compiler.
        void setPack(std::shared_ptr<const pack::GamePack> pack);
        [[nodiscard]] std::string startPackedGame();

        // Throws the Luau VM away and builds a fresh one with the same
        // services bound. Every script connection and task dies with it; the
        // World is untouched. Used by editor Stop.
        void resetScripting();
        // Luau runtime errors from callbacks; stderr when unset.
        void setDiagnosticHandler(std::function<void(std::string_view)> handler);
        // Same, with the level (a script's warn() arrives as a Warning, its
        // errors as Error). Takes precedence over the plain handler when set.
        void setLeveledDiagnosticHandler(std::function<void(std::string_view, LogLevel)> handler) {
            leveledDiagnosticHandler_ = std::move(handler);
        }
        // Luau print(); stdout when unset. Survives resetScripting().
        void setPrintHandler(std::function<void(std::string_view)> handler);
        // Everything printed, warned or failed with, plus network events (the F9 panel reads it).
        [[nodiscard]] DebugLog &debugLog() noexcept { return debugLog_; }
        [[nodiscard]] NetworkService *network() noexcept { return network_; }

        // Observer and default camera live for the whole Engine lifetime and
        // never belong to a scene.
        [[nodiscard]] bool isEngineOwned(const Instance &instance) const noexcept;
        // Reflection context bound to this Engine's simulation and assets.
        [[nodiscard]] reflection::PropertyContext propertyContext();

        // Mesh assets: "<asset id>" or "<asset id>#<mesh index>" for a file
        // that holds several meshes. Imported once and cached by that key.
        void setAssetLocator(AssetLocator locator);
        [[nodiscard]] std::optional<render::MeshId> meshForAsset(std::string_view assetKey);
        // Packed game: cooked VisualAssetBundle bytes by asset id, instead of
        // importing a model file. Takes precedence over the asset locator.
        void setCookedMeshProvider(std::function<std::optional<std::string>(std::string_view)> provider);

        // Reimport (E2): forgets the cached meshes of `assetId`, loads the
        // source again and repoints every MeshPart using it. Returns how many
        // MeshParts were updated (the "affected references").
        std::size_t reloadMeshAsset(std::string_view assetId);
        // Number of meshes in an asset's source file (0 if it cannot load).
        [[nodiscard]] std::size_t meshCountForAsset(std::string_view assetId);
        // CPU skin of a skinned mesh asset (same key as meshForAsset), null
        // for a static mesh. Needs an initialized Engine, like meshes.
        [[nodiscard]] std::shared_ptr<const SkinnedMeshSource> skinForAsset(std::string_view assetKey);
        [[nodiscard]] std::optional<LocalBounds> meshBoundsForAsset(std::string_view assetKey);
        // Animation clip by "<asset id>" (the file's first clip) or "<asset
        // id>#<clip name>" (or "#<index>"). Imports CPU data only, so it
        // works headless. Null for an unknown asset or clip.
        [[nodiscard]] std::shared_ptr<const AnimationClip> animationClip(std::string_view key);
        [[nodiscard]] std::vector<std::string> animationClipNames(std::string_view assetId);
        // Motion-matching database (.yorkmotion) by asset id, parsed once and
        // cached; from the game pack in a built game. Null when unknown.
        [[nodiscard]] std::shared_ptr<const MotionDatabase> motionDatabase(std::string_view assetId);
        // Drops a cached database so the next motionDatabase() reads the file
        // again. The editor calls this after saving edits in place.
        void forgetMotionDatabase(std::string_view assetId);

        [[nodiscard]] World &world() noexcept { return world_; }
        [[nodiscard]] const World &world() const noexcept { return world_; }
        [[nodiscard]] ObserverInstance &observer() noexcept { return *observer_; }
        [[nodiscard]] const ObserverInstance &observer() const noexcept { return *observer_; }
        [[nodiscard]] CameraInstance *defaultCamera() noexcept { return defaultCamera_; }
        [[nodiscard]] const CameraInstance *defaultCamera() const noexcept { return defaultCamera_; }
        [[nodiscard]] const VisualScene &visualScene() const noexcept { return visualScene_; }
        [[nodiscard]] AnimationSystem &animation() noexcept { return animation_; }
        // Terrain chunks, Forest trees and Grass, drawn with the World.
        [[nodiscard]] Landscape &landscape() noexcept { return landscape_; }
        [[nodiscard]] physics::Simulation &simulation() noexcept { return simulation_; }
        // Every Fluid in the World: stepped with the physics, drawn with the World.
        [[nodiscard]] FluidSystem &fluids() noexcept { return fluids_; }
        [[nodiscard]] const physics::Simulation &simulation() const noexcept { return simulation_; }
        [[nodiscard]] LuauRuntime &scripting() noexcept { return *scripting_; }
        [[nodiscard]] const LuauRuntime &scripting() const noexcept { return *scripting_; }
        // Hosts that draw their own UI around the game (the editor) need the
        // window for input and the visual engine for render-to-texture.
        // Throw std::logic_error on a headless Engine; check isHeadless() first.
        [[nodiscard]] platform::Window &window() { requireGpu(); return *window_; }
        [[nodiscard]] render::VisualEngine &visualEngine() { requireGpu(); return *visualEngine_; }
        [[nodiscard]] bool isHeadless() const noexcept { return headless_; }
        // Ends run() at the next frame boundary; safe from any thread.
        void requestQuit() noexcept;
        [[nodiscard]] bool quitRequested() const noexcept;
        // Mutes keyboard and/or mouse for the game while host UI owns them.
        void setGameInputSuspended(const bool keyboard, const bool mouse) noexcept {
            if (inputDevice_) inputDevice_->setSuspended(keyboard, mouse);
        }

        template <typename T, typename... Args>
        T &addService(Args &&...args) {
            static_assert(std::is_base_of_v<Service, T>,
                          "Engine services must derive from engine::Service");
            if (getService<T>() != nullptr)
                throw std::logic_error("Engine already owns a service of this type");
            auto service = std::make_unique<T>(std::forward<Args>(args)...);
            if (service->parent() != nullptr)
                throw std::logic_error("Services must remain parentless");
            T &result = *service;
            services_.push_back(std::move(service));
            return result;
        }

        template <typename T>
        [[nodiscard]] T *getService() noexcept {
            static_assert(std::is_base_of_v<Service, T>,
                          "Engine services must derive from engine::Service");
            for (const auto &service : services_)
                if (auto *result = dynamic_cast<T *>(service.get()))
                    return result;
            return nullptr;
        }

        template <typename T>
        [[nodiscard]] const T *getService() const noexcept {
            static_assert(std::is_base_of_v<Service, T>,
                          "Engine services must derive from engine::Service");
            for (const auto &service : services_)
                if (auto *result = dynamic_cast<const T *>(service.get()))
                    return result;
            return nullptr;
        }

        [[nodiscard]] render::SceneAssetHandles loadSceneData(const types::VisualAssetBundle &data);
        void setAmbientColor(glm::vec3 color) noexcept { ambientColor_ = color; }
        [[nodiscard]] glm::vec3 ambientColor() const noexcept { return ambientColor_; }

        // The built-in procedural material directory, populated on initialize.
        [[nodiscard]] const MaterialLibrary &materials() const noexcept { return materials_; }

    private:
        void renderWorld(const CameraInstance *cameraOverride = nullptr, bool drawUi = true);
        // The capture handler game.Graphics calls: direct on the main thread,
        // or queued to it (and waited for) from the simulation worker.
        [[nodiscard]] CameraCapture scriptCapture(const CameraInstance *camera, std::uint32_t width,
                                                  std::uint32_t height, bool includeUi);
        // Feeds this frame's material demand to the PBR streamer, which swaps
        // textures to the resolution the screen can show.
        void streamMaterials(std::span<const render::RenderItem> items, const render::RenderCamera &camera,
                             float viewportHeightPx);
        [[nodiscard]] float viewportHeightPx(int windowHeight) const;
        // Sizes the UI to the window (or the offscreen viewport), feeds it the
        // pointer and typing when `interactive`, lays it out, and tells the
        // input device whether the UI owns the mouse.
        void updateUi(float deltaSeconds, bool interactive);
        void bindScripting();
        void requestScene(std::string_view name);
        void applyRequestedScene();

        // ---- overlapped frame loop (Engine::run) ---------------------------
        // run() simulates frame k on simWorker_ while the main thread submits
        // the render snapshot of frame k-1, so physics/scripts/animation leave
        // the render frame's critical path. gatherFrame() builds a snapshot on
        // the main thread after the sim job joins (the data half of
        // renderWorld); submitFrame() hands a prior snapshot to the GPU while
        // the next sim job runs. A snapshot copies everything the sim can
        // mutate (skinned vertices, UI draw data, lights, vignettes, instance
        // transforms) into Engine-owned storage, so the two threads never share
        // mutable memory. YORK_SERIAL_FRAME=1 restores the exact serial loop.

        // One frame's render input, fully owned: its spans point into this
        // struct's own storage, never into live scene memory the sim mutates.
        struct FrameSnapshot {
            bool valid{false};   // false frames (no camera / zero-size target) are skipped
            bool hasUi{false};
            render::RenderCamera camera;
            glm::vec3 ambientColor{0.08f, 0.08f, 0.08f};
            std::vector<render::RenderItem> items;
            // Backing store for every item's deformedVertices span, concatenated.
            std::vector<types::Vertex> deformedStore;
            std::vector<render::InstanceBatch> batches;
            // Backing store for every batch's transforms span, concatenated.
            std::vector<glm::mat4> transformStore;
            std::vector<render::FluidDraw> fluids;
            // Backing store for every liquid's particles span, concatenated.
            std::vector<render::FluidParticle> particleStore;
            std::vector<render::FluidStain> stainStore;
            std::vector<types::Light> lights;
            std::vector<render::ScreenVignette> vignettes;
            render::PostProcessSettings post;
            render::SkySettings sky;
            types::UiDrawData ui;
        };

        void runSerial(const UpdateFunction &update);
        void gatherFrame(FrameSnapshot &snapshot);
        // Main thread only: pushes changed GraphicsService values to the renderer.
        void applyGraphicsChanges();
        void submitFrame(const FrameSnapshot &snapshot);
        // Reads window geometry on the main thread for updateUi, which runs on
        // the sim worker and must not call GLFW (main-thread-only on macOS).
        void captureWindowGeometry();
        void startSimWorker();
        void stopSimWorker();
        void launchSimJob(std::function<void()> job);
        void joinSimJob();
        // Everything one model file provides, uploaded and CPU-side.
        struct ImportedModel {
            std::vector<render::MeshId> meshes;
            // Parallel to meshes; null for a static mesh.
            std::vector<std::shared_ptr<const SkinnedMeshSource>> skins;
            // Parallel to meshes: bind-pose extents in mesh units.
            std::vector<LocalBounds> bounds;
            // The file's mesh nodes (name, mesh index, transform in the file).
            std::vector<types::SceneObjectData> objects;
        };
    public:
        // An imported model file: GPU meshes and its node layout, for systems
        // that assemble meshes themselves (Forest LODs). Null if unavailable.
        [[nodiscard]] const ImportedModel *model(std::string_view assetId) { return importedModel(assetId); }
    private:
        [[nodiscard]] const ImportedModel *importedModel(std::string_view assetId);
        // The asset's source (or cooked) data; nullopt for an unknown asset.
        [[nodiscard]] std::optional<types::VisualAssetBundle> loadBundle(std::string_view assetId);
        [[nodiscard]] const std::vector<std::shared_ptr<const AnimationClip>> *importedClips(std::string_view assetId);
        [[nodiscard]] static std::vector<std::shared_ptr<const SkinnedMeshSource>> skinsOf(
            const types::VisualAssetBundle &bundle);

        void requireGpu() const {
            if (headless_) throw std::logic_error("this Engine is headless: it has no window or renderer");
        }
        void runHeadless(const UpdateFunction &update);
        // The GPU upload, or dummy ids when headless.
        [[nodiscard]] render::SceneAssetHandles uploadVisual(const types::VisualAssetBundle &data);
        void retireVisual(render::SceneAssetHandles handles);

        // Null when headless.
        std::unique_ptr<platform::Window> window_;
        std::unique_ptr<render::VisualEngine> visualEngine_;
        const bool headless_{false};
        double headlessTickRate_{60.0};
        std::atomic<bool> quitRequested_{false};
        std::uint64_t syntheticVisualId_{0};
        World world_;
        VisualScene visualScene_;
        MaterialLibrary materials_;
        PbrMaterialStore pbrMaterials_;
        AnimationSystem animation_;
        Environment environment_;
        Landscape landscape_;
        physics::Simulation simulation_;
        // Steps on the simulation's ticks: declared after it, destroyed before it.
        FluidSystem fluids_;
        std::unique_ptr<input::WindowInputDevice> inputDevice_;
        // Destroy scripting before the World and services it will eventually bind.
        std::vector<std::unique_ptr<Service>> services_;
        std::unique_ptr<LuauRuntime> scripting_;
        std::filesystem::path moduleRoot_;
        std::function<void(std::string_view)> diagnosticHandler_;
        std::function<void(std::string_view, LogLevel)> leveledDiagnosticHandler_;
        std::function<void(std::string_view)> printHandler_;
        AssetLocator assetLocator_;
        std::function<std::optional<std::string>(std::string_view)> cookedMeshProvider_;
        std::shared_ptr<const pack::GamePack> pack_;
        std::map<std::string, std::shared_ptr<const MotionDatabase>, std::less<>> motionDatabases_;
        std::optional<Project> sceneProject_;
        std::optional<std::pair<std::string, std::string>> pendingScene_;
        std::size_t sceneRevision_{};
        // Asset ID -> every mesh uploaded from that file, in file order.
        std::map<std::string, ImportedModel, std::less<>> meshAssets_;
        // Asset ID -> its clips, in file order. Separate from meshes: clips
        // need no GPU, and many clip files have no mesh at all.
        std::map<std::string, std::vector<std::shared_ptr<const AnimationClip>>, std::less<>> clipAssets_;
        ObserverInstance *observer_{};
        CameraInstance *defaultCamera_{};
        Event<Instance *>::Connection defaultCameraDestroyingConnection_;
        glm::vec3 ambientColor_;
        // This frame's lights: the scene's plus the sun or moon.
        std::vector<types::Light> frameLights_;
        // This frame's items and instanced batches: the scene's plus the
        // Landscape's (whose transforms it keeps until the next frame).
        std::vector<render::RenderItem> frameItems_;
        std::vector<render::InstanceBatch> frameBatches_;
        std::vector<render::FluidDraw> frameFluids_;
        bool initialized_{};

        // ---- overlapped frame loop state -----------------------------------
        // Two alternating snapshot slots: the main thread gathers into one
        // while the previous one is being submitted to the GPU.
        std::array<FrameSnapshot, 2> snapshots_{};
        // Serialises GPU access between a script-driven asset upload on the sim
        // worker (meshForAsset / Landscape uploads) and renderFrame on the main
        // thread; MoltenVK is not internally synchronised. Uncontended in the
        // common frame that uploads nothing.
        std::mutex gpuMutex_;
        // While true (overlapped run only), updateUi reads the captured window
        // geometry below instead of calling GLFW off the main thread.
        bool deferWindowQueries_{false};
        int frameLimit_{0};
        GraphicsService *graphics_{nullptr};
        DebugLog debugLog_;
        NetworkService *network_{nullptr};
        NetworkService::Config netConfig_;
        [[nodiscard]] std::string beginNetwork();
        [[nodiscard]] double clockNow() const;
        std::function<double()> clock_;
        void reportDiagnostic(std::string_view message, LogLevel level = LogLevel::Error);
        bool autoRenderScale_{false};
        int capturedWindowWidth_{};
        int capturedWindowHeight_{};
        int capturedFramebufferWidth_{};
        int capturedFramebufferHeight_{};
        std::optional<vk::Extent2D> capturedViewport_{};
        // Persistent simulation worker: one job per frame, driven by the
        // condition variable, never spawned per frame.
        std::jthread simWorker_;
        std::mutex simMutex_;
        std::condition_variable simCv_;
        std::function<void()> simJob_;
        bool simJobReady_{false};
        bool simJobDone_{true};
        bool simWorkerStop_{false};
        // A capture a script asked for on the sim worker; joinSimJob renders
        // it on the main thread while the worker waits (guarded by simMutex_).
        struct CaptureRequest {
            const CameraInstance *camera{};
            std::uint32_t width{};
            std::uint32_t height{};
            bool includeUi{};
            bool done{};
            CameraCapture result;
            std::exception_ptr error;
        };
        CaptureRequest *pendingCapture_{nullptr};
    };
}

#endif // YORK_ENGINE_ENGINE_HXX
