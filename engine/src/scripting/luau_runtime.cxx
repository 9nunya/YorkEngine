#include "engine/scripting/luau_runtime.hxx"

#include "engine/scripting/detail/enum_bridge.hxx"
#include "engine/scripting/detail/file_system_bridge.hxx"
#include "engine/scripting/detail/input_bridge.hxx"
#include "engine/scripting/detail/instance_bridge.hxx"
#include "engine/scripting/detail/run_service_bridge.hxx"
#include "engine/scripting/detail/script_signal.hxx"
#include "engine/scripting/detail/task_scheduler.hxx"
#include "engine/scripting/detail/window_bridge.hxx"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "engine/filesystem/file_system_service.hxx"
#include "engine/input/input_service.hxx"
#include "engine/render/camera_instance.hxx"
#include "engine/window/window_service.hxx"
#include "lua.h"
#include "lualib.h"
#include "luacode.h"

namespace york::engine {
    namespace {
        constexpr const char *moduleCacheKey = "York.Modules";

        int traceError(lua_State *thread) {
            const char *message = lua_tostring(thread, 1);
            std::string diagnostic = message ? message : "unknown Luau error";
            const char *trace = lua_debugtrace(thread);
            if (trace && *trace) diagnostic += "\nstack backtrace:\n" + std::string{trace};
            lua_pushlstring(thread, diagnostic.data(), diagnostic.size());
            return 1;
        }
    }

    class LuauRuntime::Impl {
    public:
        explicit Impl(World *world, physics::Simulation *simulation, std::chrono::milliseconds executionBudget)
            : budget{executionBudget} {
            if (budget <= std::chrono::milliseconds::zero())
                throw std::invalid_argument("Luau execution budget must be positive");
            state = luaL_newstate();
            if (!state) throw std::bad_alloc{};
            luaL_openlibs(state);
            lua_callbacks(state)->userdata = this;
            lua_callbacks(state)->interrupt = [](lua_State *thread, int gc) {
                if (gc >= 0) return;
                auto *runtime = static_cast<Impl *>(lua_callbacks(thread)->userdata);
                if (runtime->running && std::chrono::steady_clock::now() >= runtime->deadline)
                    luaL_error(thread, "script execution budget exceeded");
            };
            if (world) {
                runService = std::make_unique<RunServiceBridge>(state, simulation,
                    [this](int reference, const scripting::detail::PushArguments &arguments) {
                        return invoke(reference, arguments);
                    });
                bridge = std::make_unique<InstanceBridge>(*world, simulation, runService.get());
                bridge->install(state);
                runService->install();
            }
            installRequire();
            scripting::detail::installEnums(state);
            tasks = std::make_unique<scripting::detail::TaskScheduler>(state,
                [this](lua_State *thread, int arguments, lua_State *from) {
                    return runTaskThread(thread, arguments, nullptr, from);
                },
                [this](lua_State *thread, const scripting::detail::PushArguments &arguments) {
                    return runTaskThread(thread, 0, &arguments, state);
                });
            tasks->install();
            // Do not seal yet. Engine publishes game.InputService and game.Camera
            // after constructing the VM; sealing happens on first execution.
        }

        void seal() {
            if (sealed) return;
            luaL_sandbox(state);
            sealed = true;
        }

        ~Impl() {
            // Disconnect callbacks and release registry references while the VM
            // still exists, then finalize userdata while the Instance bridge lives.
            inputBridge.reset();
            runService.reset();
            if (tasks) {
                tasks->shutdown();
                tasks.reset();
            }
            lua_close(state);
        }

        std::string invoke(int reference, const scripting::detail::PushArguments &arguments) {
            // Native Instance events may fire synchronously during a script or
            // another callback. Nested calls share the outer deadline and have
            // a bounded depth rather than silently dropping the event.
            if (callbackDepth >= 64) return "Luau callback nesting limit exceeded";
            lua_State *thread = lua_newthread(state);
            lua_pushcfunction(thread, traceError, "York.traceError");
            lua_getref(thread, reference);
            const int argumentCount = arguments ? arguments(thread) : 0;
            const bool nested = running;
            if (!nested) {
                running = true;
                deadline = std::chrono::steady_clock::now() + budget;
            }
            ++callbackDepth;
            const int status = lua_pcall(thread, argumentCount, 0, 1);
            --callbackDepth;
            if (!nested) running = false;
            std::string error;
            if (status != LUA_OK) {
                const char *message = lua_tostring(thread, -1);
                error = message ? message : "unknown Luau callback error";
            }
            lua_pop(state, 1);
            return error;
        }

        scripting::detail::TaskResumeResult runTaskThread(
            lua_State *thread, const int arguments,
            const scripting::detail::PushArguments *resumeArguments, lua_State *from) {
            scripting::detail::TaskResumeResult result;
            if (callbackDepth >= 64) {
                result.error = "Luau callback nesting limit exceeded";
                return result;
            }
            const int argumentCount = resumeArguments && *resumeArguments
                ? (*resumeArguments)(thread) : arguments;
            const bool nested = running;
            if (!nested) {
                running = true;
                deadline = std::chrono::steady_clock::now() + budget;
            }
            ++callbackDepth;
            const int status = lua_resume(thread, from, argumentCount);
            --callbackDepth;
            if (!nested) running = false;
            if (status == LUA_YIELD) {
                result.yielded = true;
                return result;
            }
            if (status != LUA_OK) {
                const char *message = lua_tostring(thread, -1);
                result.error = message ? message : "unknown Luau task error";
                const char *trace = lua_debugtrace(thread);
                if (trace && *trace) result.error += "\nstack backtrace:\n" + std::string{trace};
                lua_settop(thread, 0);
                return result;
            }
            lua_settop(thread, 0);
            return result;
        }

        std::string execute(std::string_view source, std::string_view sourceName) {
            if (running) throw std::logic_error("Luau runtime cannot execute recursively");
            seal();
            const std::string name{sourceName.empty() ? "script.luau" : sourceName};
            size_t bytecodeSize = 0;
            std::unique_ptr<char, decltype(&std::free)> bytecode{
                luau_compile(source.data(), source.size(), nullptr, &bytecodeSize), &std::free};
            if (!bytecode) throw std::bad_alloc{};

            lua_State *thread = lua_newthread(state);
            luaL_sandboxthread(thread);
            const std::string chunkName = "@" + name;
            lua_pushcfunction(thread, traceError, "York.traceError");
            int status = luau_load(thread, chunkName.c_str(), bytecode.get(), bytecodeSize, 0);
            if (status == LUA_OK) {
                running = true;
                deadline = std::chrono::steady_clock::now() + budget;
                status = lua_pcall(thread, 0, 0, 1);
                running = false;
            }
            std::string error;
            if (status != LUA_OK) {
                const char *message = lua_tostring(thread, -1);
                error = message ? message : "unknown Luau error";
                if (error.find(name) == std::string::npos) error = name + ": " + error;
            }
            lua_pop(state, 1); // Release the execution thread and its sandbox.
            return error;
        }

        struct ModuleLocation {
            std::filesystem::path path;
            std::string name;
        };

        [[nodiscard]] ModuleLocation resolveModule(std::string_view request) const {
            if (moduleRoot.empty())
                throw std::runtime_error("require is unavailable: no module root is configured");
            std::filesystem::path relative{std::string{request}};
            if (relative.empty() || relative.is_absolute() || relative.has_root_name() ||
                relative.has_root_directory())
                throw std::runtime_error("invalid module path '" + std::string{request} + "'");
            for (const auto &component : relative)
                if (component == "..")
                    throw std::runtime_error("module path cannot contain '..': " + std::string{request});
            if (relative.extension() != ".luau") relative += ".luau";

            std::error_code error;
            const std::filesystem::path candidate =
                std::filesystem::weakly_canonical(moduleRoot / relative, error);
            if (error)
                throw std::runtime_error("cannot resolve module '" + std::string{request} +
                                         "': " + error.message());
            if (!std::filesystem::is_regular_file(candidate, error) || error)
                throw std::runtime_error("module not found: " + relative.generic_string());
            // Canonical containment rejects symlinks that point outside src/.
            auto rootComponent = moduleRoot.begin();
            auto candidateComponent = candidate.begin();
            for (; rootComponent != moduleRoot.end(); ++rootComponent, ++candidateComponent)
                if (candidateComponent == candidate.end() || *rootComponent != *candidateComponent)
                    throw std::runtime_error("module escapes the project root: " + relative.generic_string());
            return {candidate, candidate.lexically_relative(moduleRoot).generic_string()};
        }

        [[nodiscard]] static std::string readModule(const std::filesystem::path &path) {
            std::ifstream file{path, std::ios::binary};
            if (!file)
                throw std::runtime_error("cannot read module: " + path.generic_string());
            std::string source{std::istreambuf_iterator<char>{file}, {}};
            if (file.bad())
                throw std::runtime_error("failed reading module: " + path.generic_string());
            return source;
        }

        void installRequire() {
            lua_pushlightuserdata(state, this);
            lua_pushcclosure(state, requireCallback, "require", 1);
            lua_setglobal(state, "require");
        }

        static int requireCallback(lua_State *thread) {
            auto *runtime = static_cast<Impl *>(lua_touserdata(thread, lua_upvalueindex(1)));
            size_t length = 0;
            const char *request = luaL_checklstring(thread, 1, &length);
            try {
                return runtime->loadModule(thread, std::string_view{request, length});
            } catch (const std::exception &error) {
                // Convert C++ diagnostics into a normal Luau error so pcall and
                // the runtime's source-labelled reporting can handle them.
                lua_pushstring(thread, error.what());
                lua_error(thread);
            }
            return 0;
        }

        int loadModule(lua_State *thread, std::string_view request) {
            const ModuleLocation location = resolveModule(request);
            const std::string key = location.path.string();

            if (!getModuleCache(thread))
                throw std::runtime_error("module cache is unavailable");
            lua_getfield(thread, -1, key.c_str());
            if (!lua_isnil(thread, -1)) {
                lua_remove(thread, -2);
                return 1;
            }
            lua_pop(thread, 2); // nil value and cache table

            if (std::find(loading.begin(), loading.end(), key) != loading.end())
                throw std::runtime_error("cyclic require of '" + std::string{request} + "'");

            const std::string source = readModule(location.path);
            size_t bytecodeSize = 0;
            std::unique_ptr<char, decltype(&std::free)> bytecode{
                luau_compile(source.data(), source.size(), nullptr, &bytecodeSize), &std::free};
            if (!bytecode) throw std::bad_alloc{};

            lua_State *module = lua_newthread(thread);
            luaL_sandboxthread(module);
            const std::string chunkName = "@" + location.name;
            lua_pushcfunction(module, traceError, "York.traceError");
            int status = luau_load(module, chunkName.c_str(), bytecode.get(), bytecodeSize, 0);

            const bool nested = running;
            if (!nested) {
                running = true;
                deadline = std::chrono::steady_clock::now() + budget;
            }
            loading.push_back(key);
            if (status == LUA_OK)
                status = lua_pcall(module, 0, 1, 1);
            loading.pop_back();
            if (!nested) running = false;

            if (status != LUA_OK) {
                const char *message = lua_tostring(module, -1);
                std::string error = message ? message : "unknown module error";
                lua_pop(thread, 1); // the module thread
                throw std::runtime_error("module '" + location.name + "': " + error);
            }
            if (lua_isnil(module, -1)) {
                // Luau modules conventionally return a table, but a module that
                // returns nothing is still a valid side-effecting import.
                lua_pop(module, 1);
                lua_pushboolean(module, true);
            }
            lua_xmove(module, thread, 1);
            lua_remove(thread, -2); // the module thread beneath the result

            if (!getModuleCache(thread))
                throw std::runtime_error("module cache is unavailable");
            lua_pushvalue(thread, -2);
            lua_setfield(thread, -2, key.c_str());
            lua_pop(thread, 1);
            return 1;
        }

        // Pushes the shared module cache table, creating it on first use.
        bool getModuleCache(lua_State *thread) {
            lua_getfield(thread, LUA_REGISTRYINDEX, moduleCacheKey);
            if (lua_istable(thread, -1))
                return true;
            lua_pop(thread, 1);
            lua_newtable(thread);
            lua_pushvalue(thread, -1);
            lua_setfield(thread, LUA_REGISTRYINDEX, moduleCacheKey);
            return true;
        }

        void setModuleRoot(const std::filesystem::path &root) {
            std::error_code error;
            const std::filesystem::path canonical = std::filesystem::weakly_canonical(root, error);
            if (error || !std::filesystem::is_directory(canonical, error) || error)
                throw std::invalid_argument("Luau module root must be an existing directory: " +
                                            root.generic_string());
            moduleRoot = canonical;
            loading.clear();
            // Cached values may come from another project root. Drop them so a
            // reload cannot alias two differently rooted modules.
            lua_pushnil(state);
            lua_setfield(state, LUA_REGISTRYINDEX, moduleCacheKey);
        }

        void setInput(InputService &input) {
            if (!bridge)
                throw std::logic_error("Luau input requires a World-backed runtime");
            if (sealed)
                throw std::logic_error("game services must be published before the first script executes");
            inputBridge = std::make_unique<InputServiceBridge>(state, input,
                [this](int reference, const scripting::detail::PushArguments &arguments) {
                    return invoke(reference, arguments);
                });
            inputBridge->install();
        }

        void setWindowService(WindowService &service) {
            if (!bridge)
                throw std::logic_error("Luau window controls require a World-backed runtime");
            if (sealed)
                throw std::logic_error("game services must be published before the first script executes");
            scripting::detail::installWindowService(state, service);
        }

        void setFileSystem(FileSystemService &service) {
            if (!bridge)
                throw std::logic_error("Luau file access requires a World-backed runtime");
            if (sealed)
                throw std::logic_error("game services must be published before the first script executes");
            scripting::detail::installFileSystem(state, service);
        }

        void setCamera(CameraInstance &camera) {
            if (!bridge)
                throw std::logic_error("Luau camera requires a World-backed runtime");
            if (sealed)
                throw std::logic_error("game services must be published before the first script executes");
            bridge->setCamera(state, &camera);
        }

        lua_State *state{};
        std::unique_ptr<InstanceBridge> bridge;
        std::unique_ptr<RunServiceBridge> runService;
        std::unique_ptr<InputServiceBridge> inputBridge;
        std::unique_ptr<scripting::detail::TaskScheduler> tasks;
        std::chrono::milliseconds budget;
        std::chrono::steady_clock::time_point deadline{};
        bool running{};
        bool sealed{};
        unsigned callbackDepth{};
        std::filesystem::path moduleRoot;
        std::vector<std::string> loading;
    };

    LuauRuntime::LuauRuntime(std::chrono::milliseconds budget) : impl_{std::make_unique<Impl>(nullptr, nullptr, budget)} {}
    LuauRuntime::LuauRuntime(World &world, std::chrono::milliseconds budget)
        : impl_{std::make_unique<Impl>(&world, nullptr, budget)} {}
    LuauRuntime::LuauRuntime(World &world, physics::Simulation &simulation, std::chrono::milliseconds budget)
        : impl_{std::make_unique<Impl>(&world, &simulation, budget)} {}
    LuauRuntime::~LuauRuntime() = default;

    std::string LuauRuntime::execute(std::string_view source, std::string_view sourceName) {
        return impl_->execute(source, sourceName);
    }

    std::size_t LuauRuntime::memoryBytes() const noexcept {
        return lua_totalbytes(impl_->state, -1);
    }

    void LuauRuntime::setModuleRoot(const std::filesystem::path &root) {
        impl_->setModuleRoot(root);
    }

    void LuauRuntime::setInput(InputService &input) {
        impl_->setInput(input);
    }

    void LuauRuntime::setWindowService(WindowService &service) {
        impl_->setWindowService(service);
    }

    void LuauRuntime::setFileSystem(FileSystemService &service) {
        impl_->setFileSystem(service);
    }

    void LuauRuntime::setCamera(CameraInstance &camera) {
        impl_->setCamera(camera);
    }

    void LuauRuntime::heartbeat(float deltaSeconds) {
        if (!std::isfinite(deltaSeconds) || deltaSeconds < 0.0f)
            throw std::invalid_argument("invalid Heartbeat delta");
        // Waiting task threads resume before RunService.Heartbeat listeners.
        if (impl_->tasks) impl_->tasks->tick(deltaSeconds);
        if (impl_->runService) impl_->runService->heartbeat(deltaSeconds);
    }

    std::vector<std::string> LuauRuntime::takeDiagnostics() {
        std::vector<std::string> diagnostics;
        const auto append = [&diagnostics](std::vector<std::string> next) {
            diagnostics.insert(diagnostics.end(),
                std::make_move_iterator(next.begin()), std::make_move_iterator(next.end()));
        };
        if (impl_->runService) append(impl_->runService->takeDiagnostics());
        if (impl_->inputBridge) append(impl_->inputBridge->takeDiagnostics());
        if (impl_->tasks) append(impl_->tasks->takeDiagnostics());
        return diagnostics;
    }
}
