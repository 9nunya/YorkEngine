#ifndef YORK_ENGINE_LUAU_RUNTIME_HXX
#define YORK_ENGINE_LUAU_RUNTIME_HXX

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "engine/reflection/reflection.hxx"
#include "engine/scripting/run_context.hxx"

struct lua_State;

namespace york::render { struct WoundSheet; }

namespace york::engine {
    class World;
    class AnimationClip;
    class MotionDatabase;
    class AudioService;
    class CameraInstance;
    class InputService;
    class WindowService;
    class GraphicsService;
    class NetworkService;
    class ShellService;
    class LoadingService;
    class AssetService;
    class FileSystemService;
    class UiService;
    namespace physics { class Simulation; }
}

namespace york::engine {
    // ---- debugging (E3 debug-session seam) --------------------------------

    struct LuauVariable {
        std::string name;
        std::string type;
        std::string value;
        // Table fields, one level deep (capped), for the Locals tree.
        std::vector<LuauVariable> children;
    };

    struct LuauStackFrame {
        // Chunk name without the leading '@' (e.g. "controller/getup.luau").
        std::string source;
        std::string function;
        int line{};
        std::vector<LuauVariable> locals;
    };

    enum class LuauPauseReason { Breakpoint, Step, Error, PauseRequest };

    struct LuauPause {
        LuauPauseReason reason{};
        // Error message for LuauPauseReason::Error.
        std::string message;
        // Innermost frame first; C frames are left out.
        std::vector<LuauStackFrame> frames;
    };

    enum class LuauResume { Continue, StepOver, StepInto, StepOut };

    // The host is called synchronously on the script's own stack whenever the
    // VM pauses, and returns how to carry on. While inside paused() the host
    // may call LuauRuntime::evaluate; it must not step the simulation or run
    // other scripts (the editor runs UI-only frames until the user resumes).
    class LuauDebugHost {
    public:
        virtual ~LuauDebugHost() = default;
        virtual LuauResume paused(const LuauPause &pause) = 0;
    };

    // Owns one Luau VM. Each top-level execution receives a separate sandboxed
    // global environment. The execution budget applies at Luau VM interrupt
    // points; it cannot preempt a blocking native function or compilation.
    // Globals the Luau compiler must not treat as constant (no import
    // caching of `game.X.Y` chains). Every compile of engine scripts, the
    // game builder's included, has to pass these.
    [[nodiscard]] const char *const *luauMutableGlobals();

    class LuauRuntime {
    public:
        explicit LuauRuntime(std::chrono::milliseconds budget = std::chrono::milliseconds{100});
        // The World and, if provided, Simulation must outlive this runtime.
        // Lua handles are invalidated when their native Instance is destroyed.
        explicit LuauRuntime(World &world, std::chrono::milliseconds budget = std::chrono::milliseconds{100});
        LuauRuntime(World &world, physics::Simulation &simulation,
                    std::chrono::milliseconds budget = std::chrono::milliseconds{100});
        ~LuauRuntime();
        LuauRuntime(const LuauRuntime &) = delete;
        LuauRuntime &operator=(const LuauRuntime &) = delete;

        // Compiles trusted source and runs it synchronously. Returns an empty
        // string on success, otherwise a source-labelled diagnostic.
        [[nodiscard]] std::string execute(std::string_view source, std::string_view sourceName);
        [[nodiscard]] std::size_t memoryBytes() const noexcept;
        // Enables `require` for .luau modules below this project source root.
        // Modules are cached per canonical path and may not escape the root.
        void setModuleRoot(const std::filesystem::path &root);
        // Restricts which script contexts run this launch. Local (all three)
        // by default. A required module whose context is excluded raises an
        // error, so a server-only run cannot pull in client logic.
        void setActiveContexts(RunContextMask contexts);
        // Strict net mode (the default): a script may not write a replicated instance it does not own
        // (any script on a client; client-context scripts in Standalone and Host).
        void setStrictNet(bool strict);
        // Made by a client-context script: local to this process's client, never replicated, always writable by it.
        [[nodiscard]] bool isClientMade(const Instance &instance) const;
        // Publishes game.Net (typed packets, players, replication controls). Before the first execute().
        void setNetwork(NetworkService &service);
        // Publishes game.ShellService (switch the engine's own interfaces on and off).
        void setShell(ShellService &service);
        // Publishes game.Loading (what the engine is loading, and when it is done).
        void setLoading(LoadingService &service);
        // Publishes game.Assets (load, group, watch and unload assets; memory and budgets).
        void setAssets(AssetService &service);
        // Publishes game.InputService. The service must outlive the VM. Must
        // run before the first execute(), which seals the globals.
        void setInput(InputService &input);
        // Publishes game.WindowService for moving, sizing, and fullscreen control.
        void setWindowService(WindowService &service);
        // Publishes game.GraphicsService (also game.Graphics): quality presets,
        // anti-aliasing and render settings.
        void setGraphics(GraphicsService &service);
        // Publishes game.FileSystem rooted at the service's sandbox directory.
        void setFileSystem(FileSystemService &service);
        // Publishes game.AudioService (also game.Audio). The service must
        // outlive the VM. Must run before the first execute(), which seals the
        // globals.
        void setAudio(AudioService &service);
        // Publishes game.Camera. The Engine-owned camera must outlive the VM.
        // Must run before the first execute(), which seals the globals.
        void setCamera(CameraInstance &camera);
        // Publishes game.UiService (surface size, pointer-over-UI). UI
        // Instances and their events work without it. Must run before the
        // first execute(), which seals the globals.
        void setUi(UiService &service);
        // Publishes game.SceneService; requests are handled by the host.
        void setSceneLoader(std::function<void(std::string_view)> request);
        // Where Animator:LoadAnimation finds clips: "<asset id>" or
        // "<asset id>#<clip name or index>". May be set at any time.
        void setAnimationClips(std::function<std::shared_ptr<const AnimationClip>(std::string_view)> resolver);
        // Where MotionMatcher:LoadDatabase finds .yorkmotion asset ids.
        // Where MeshPart:SetWounds finds its two images, by asset id.
        void setWoundSheets(std::function<std::shared_ptr<const render::WoundSheet>(std::string_view, std::string_view)> resolver);
        void setMotionDatabases(std::function<std::shared_ptr<const MotionDatabase>(std::string_view)> resolver);
        // Asset resolvers for properties scripts set (MeshPart.MeshAsset).
        void setPropertyContext(reflection::PropertyContext context);
        // Dispatch Heartbeat once after the frame's physics steps. Callback
        // errors disable that connection and are returned by takeDiagnostics().
        void heartbeat(float deltaSeconds);
        // Dispatch PreRender after Animators have posed the frame, for IK and
        // other final-pose corrections. Callback errors are reported like
        // Heartbeat's.
        void preRender(float deltaSeconds);
        [[nodiscard]] std::vector<std::string> takeDiagnostics();
        // Receives each print() line instead of stdout. May be set at any time.
        void setPrintHandler(std::function<void(std::string_view)> handler);
        // warn(...) goes here; without a handler it prints to stderr.
        void setWarnHandler(std::function<void(std::string_view)> handler);

        // Engine-provided modules, found by require() before the project's
        // own files and in packed games too: require("york/test") gets the
        // test framework. A source module is compiled and run once per VM;
        // a native one calls `push`, which leaves exactly one value on the
        // stack. May be added at any time; the first require caches it.
        void addBuiltinModule(std::string name, std::string source);
        void addNativeModule(std::string name, std::function<void(lua_State *)> push);

        // Packed game: resolve require() to precompiled bytecode by module
        // name ("foo/bar.luau") instead of reading and compiling .luau files.
        // When set, module loading never touches the filesystem.
        void setBytecodeProvider(std::function<std::optional<std::string>(std::string_view)> provider);
        // Runs precompiled entry bytecode (the packed main module).
        [[nodiscard]] std::string executeBytecode(std::string_view bytecode, std::string_view name);

        // Attaches a debugger; nullptr detaches it. Breakpoints and stepping
        // only cost anything while at least one breakpoint is set.
        void setDebugHost(LuauDebugHost *host);
        // Replaces the breakpoint lines of one source (chunk name without
        // '@'). Applies to chunks already loaded and to chunks loaded later.
        void setBreakpoints(std::string_view source, std::vector<int> lines);
        void setBreakOnError(bool enabled);
        // Pauses at the next interrupt point of running script code.
        void requestPause();
        // Only valid inside LuauDebugHost::paused: evaluates an expression
        // in the given frame (0 = innermost) with its locals visible.
        // Returns the value as display text, or "error: ..." on failure.
        [[nodiscard]] std::string evaluate(std::string_view expression, int frame);

    private:
        class Impl;
        std::unique_ptr<Impl> impl_;
    };
}

#endif // YORK_ENGINE_LUAU_RUNTIME_HXX
