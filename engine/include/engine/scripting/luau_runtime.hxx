#ifndef YORK_ENGINE_LUAU_RUNTIME_HXX
#define YORK_ENGINE_LUAU_RUNTIME_HXX

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace york::engine {
    class World;
    class CameraInstance;
    class InputService;
    class WindowService;
    class FileSystemService;
    namespace physics { class Simulation; }
}

namespace york::engine {
    // Owns one Luau VM. Each top-level execution receives a separate sandboxed
    // global environment. The execution budget applies at Luau VM interrupt
    // points; it cannot preempt a blocking native function or compilation.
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
        // Publishes game.InputService. The service must outlive the VM. Must
        // run before the first execute(), which seals the globals.
        void setInput(InputService &input);
        // Publishes game.WindowService for moving, sizing, and fullscreen control.
        void setWindowService(WindowService &service);
        // Publishes game.FileSystem rooted at the service's sandbox directory.
        void setFileSystem(FileSystemService &service);
        // Publishes game.Camera. The Engine-owned camera must outlive the VM.
        // Must run before the first execute(), which seals the globals.
        void setCamera(CameraInstance &camera);
        // Dispatch Heartbeat once after the frame's physics steps. Callback
        // errors disable that connection and are returned by takeDiagnostics().
        void heartbeat(float deltaSeconds);
        [[nodiscard]] std::vector<std::string> takeDiagnostics();

    private:
        class Impl;
        std::unique_ptr<Impl> impl_;
    };
}

#endif // YORK_ENGINE_LUAU_RUNTIME_HXX
