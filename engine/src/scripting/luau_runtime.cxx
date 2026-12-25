#include <unordered_map>
#include <unordered_set>
#include <thread>
#include "engine/net/network_service.hxx"
#include "engine/scripting/luau_runtime.hxx"

#include "engine/scripting/detail/animation_bridge.hxx"
#include "engine/scripting/detail/audio_bridge.hxx"
#include "engine/scripting/detail/ui_bridge.hxx"
#include "engine/scripting/detail/enum_bridge.hxx"
#include "engine/scripting/detail/file_system_bridge.hxx"
#include "engine/scripting/detail/input_bridge.hxx"
#include "engine/scripting/detail/instance_bridge.hxx"
#include "engine/scripting/detail/run_service_bridge.hxx"
#include "engine/scripting/detail/script_signal.hxx"
#include "engine/scripting/detail/task_scheduler.hxx"
#include "engine/scripting/detail/graphics_bridge.hxx"
#include "engine/scripting/detail/network_bridge.hxx"
#include "engine/scripting/detail/shell_bridge.hxx"
#include "engine/scripting/detail/loading_bridge.hxx"
#include "engine/scripting/detail/asset_bridge.hxx"
#include "engine/scripting/detail/window_bridge.hxx"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "engine/filesystem/file_system_service.hxx"
#include "engine/scripting/run_context.hxx"
#include "engine/input/input_service.hxx"
#include "engine/render/camera_instance.hxx"
#include "engine/window/window_service.hxx"
#include "lua.h"
#include "lualib.h"
#include "luacode.h"
#include "luacodegen.h"

namespace {
    // Opt-in sampling profiler (YORK_LUAU_PROFILE=1): a thread raises a flag
    // every millisecond; the next interrupt (a Luau call or loop back-edge)
    // records the script stack. Self and inclusive counts per function print
    // at exit. Off, it is one relaxed load per interrupt.
    class LuauProfiler {
    public:
        static bool enabled() {
            static const bool on = std::getenv("YORK_LUAU_PROFILE") != nullptr;
            return on;
        }
        static LuauProfiler &instance() {
            static LuauProfiler profiler;
            return profiler;
        }
        void maybeSample(lua_State *thread) {
            if (!due_.exchange(false, std::memory_order_relaxed))
                return;
            ++samples_;
            std::string seen;
            for (int level = 0; level < 24; ++level) {
                lua_Debug ar{};
                if (!lua_getinfo(thread, level, "sln", &ar))
                    break;
                if (ar.what && ar.what[0] == 'C')
                    continue;
                std::string key = std::string{ar.short_src ? ar.short_src : "?"} + ":" +
                                  std::to_string(ar.linedefined) + " " + (ar.name ? ar.name : "?");
                if (self_.empty() || level == 0 || selfPending_) {
                    ++self_[key];
                    selfPending_ = false;
                }
                if (seen.find("|" + key + "|") == std::string::npos) {
                    ++inclusive_[key];
                    seen += "|" + key + "|";
                }
            }
            selfPending_ = true;
        }
        ~LuauProfiler() {
            stop_ = true;
            if (ticker_.joinable()) ticker_.join();
            const auto print = [&](const char *title, const std::unordered_map<std::string, std::uint64_t> &map) {
                std::vector<std::pair<std::string, std::uint64_t>> list(map.begin(), map.end());
                std::sort(list.begin(), list.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
                std::fprintf(stderr, "[luau-profile] %s (of %llu samples)\n", title,
                             static_cast<unsigned long long>(samples_));
                for (std::size_t i = 0; i < std::min<std::size_t>(30, list.size()); ++i)
                    std::fprintf(stderr, "[luau-profile] %6.1f%%  %s\n",
                                 100.0 * static_cast<double>(list[i].second) / std::max<double>(1.0, samples_),
                                 list[i].first.c_str());
            };
            print("inclusive", inclusive_);
        }
    private:
        LuauProfiler() : ticker_{[this] {
            while (!stop_) {
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
                due_.store(true, std::memory_order_relaxed);
            }
        }} {}
        std::atomic<bool> due_{false};
        std::atomic<bool> stop_{false};
        bool selfPending_{false};
        std::uint64_t samples_{};
        std::unordered_map<std::string, std::uint64_t> self_, inclusive_;
        std::thread ticker_;
    };
}

namespace york::engine {
    namespace {
        constexpr const char *moduleCacheKey = "York.Modules";

        // Debug level 2 keeps local names so the editor debugger can show and
        // evaluate them; it adds debug info only and does not change codegen.
        // Level 1: level 2 inlines, and a small function would go missing from
        // error traces and breakpoints. Packed games are compiled with it.
        lua_CompileOptions compileOptions() {
            static const lua_CompileOptions options = [] {
                lua_CompileOptions defaults{};
                defaults.optimizationLevel = 1;
                defaults.debugLevel = 2;
                defaults.mutableGlobals = luauMutableGlobals();
                return defaults;
            }();
            return options;
        }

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
            // YORK_LUAU_NATIVE=0 keeps every script on the interpreter.
            const char *wanted = std::getenv("YORK_LUAU_NATIVE");
            native = (wanted == nullptr || wanted[0] != '0') && luau_codegen_supported() != 0;
            if (native) luau_codegen_create(state);
            lua_callbacks(state)->userdata = this;
            // print() goes to the host (the editor's Output panel) when one
            // is attached, and to stdout otherwise, one line per call.
            lua_pushcfunction(state, [](lua_State *thread) -> int {
                auto *runtime = static_cast<Impl *>(lua_callbacks(thread)->userdata);
                std::string line;
                const int count = lua_gettop(thread);
                for (int index = 1; index <= count; ++index) {
                    size_t length = 0;
                    const char *text = luaL_tolstring(thread, index, &length);
                    if (index > 1) line += '\t';
                    line.append(text, length);
                    lua_pop(thread, 1);
                }
                if (runtime->printHandler) {
                    runtime->printHandler(line);
                } else {
                    std::fwrite(line.data(), 1, line.size(), stdout);
                    std::fputc('\n', stdout);
                }
                return 0;
            }, "print");
            lua_setglobal(state, "print");
            lua_pushcfunction(state, [](lua_State *thread) -> int {
                auto *runtime = static_cast<Impl *>(lua_callbacks(thread)->userdata);
                std::string line;
                const int count = lua_gettop(thread);
                for (int index = 1; index <= count; ++index) {
                    size_t length = 0;
                    const char *text = luaL_tolstring(thread, index, &length);
                    if (index > 1) line += '\t';
                    line.append(text, length);
                    lua_pop(thread, 1);
                }
                if (runtime->warnHandler) runtime->warnHandler(line);
                else std::fprintf(stderr, "warn: %s\n", line.c_str());
                return 0;
            }, "warn");
            lua_setglobal(state, "warn");
            lua_callbacks(state)->interrupt = [](lua_State *thread, int gc) {
                if (gc >= 0) return;
                if (LuauProfiler::enabled()) LuauProfiler::instance().maybeSample(thread);
                auto *runtime = static_cast<Impl *>(lua_callbacks(thread)->userdata);
                if (runtime->pauseRequested.load(std::memory_order_relaxed) &&
                    runtime->pauseRequested.exchange(false) && runtime->debugHost)
                    runtime->pause(thread, LuauPauseReason::PauseRequest, {});
                // Interrupts come on every call and loop back-edge; reading the
                // clock on each one cost more than some scripts' own work. Every
                // 64th still catches a runaway script within microseconds.
                if (runtime->running && (++runtime->interruptCount & 63u) == 0 &&
                    std::chrono::steady_clock::now() >= runtime->deadline)
                    luaL_error(thread, "script execution budget exceeded");
            };
            installDebugCallbacks();
            if (world) {
                runService = std::make_unique<RunServiceBridge>(state, simulation,
                    [this](int reference, const scripting::detail::PushArguments &arguments) {
                        return invoke(reference, arguments);
                    });
                bridge = std::make_unique<InstanceBridge>(*world, simulation, runService.get());
                audioBridge = std::make_unique<AudioServiceBridge>(state,
                    [this](int reference, const scripting::detail::PushArguments &arguments) {
                        return invoke(reference, arguments);
                    });
                bridge->setAudio(audioBridge.get());
                animationBridge = std::make_unique<AnimationBridge>(state,
                    [this](int reference, const scripting::detail::PushArguments &arguments) {
                        return invoke(reference, arguments);
                    });
                animationBridge->install();
                bridge->setAnimation(animationBridge.get());
                uiBridge = std::make_unique<UiBridge>(state,
                    [this](int reference, const scripting::detail::PushArguments &arguments) {
                        return invoke(reference, arguments);
                    });
                bridge->setUi(uiBridge.get());
                uiBridge->installValues();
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
            networkBridge.reset();
            loadingBridge.reset();
            assetBridge.reset();
            audioBridge.reset();
            animationBridge.reset();
            uiBridge.reset();
            runService.reset();
            if (tasks) {
                tasks->shutdown();
                tasks.reset();
            }
            lua_close(state);
        }

        std::string invoke(int reference, const scripting::detail::PushArguments &arguments,
                           const std::function<void(lua_State *)> *readResult = nullptr) {
            // Native Instance events may fire synchronously during a script or
            // another callback. Nested calls share the outer deadline and have
            // a bounded depth rather than silently dropping the event.
            if (callbackDepth >= 64) return "Luau callback nesting limit exceeded";
            lua_State *thread = lua_newthread(state);
            lua_pushcfunction(thread, errorHandler, "York.traceError");
            lua_getref(thread, reference);
            const int argumentCount = arguments ? arguments(thread) : 0;
            const bool nested = running;
            if (!nested) {
                running = true;
                deadline = std::chrono::steady_clock::now() + budget;
            }
            ++callbackDepth;
            const int status = lua_pcall(thread, argumentCount, readResult ? 1 : 0, 1);
            --callbackDepth;
            if (!nested) running = false;
            std::string error;
            if (status != LUA_OK) {
                const char *message = lua_tostring(thread, -1);
                error = message ? message : "unknown Luau callback error";
            } else if (readResult) {
                (*readResult)(thread);   // the handler's return value is on top of the thread's stack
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
            lua_CompileOptions options = compileOptions();
            size_t bytecodeSize = 0;
            std::unique_ptr<char, decltype(&std::free)> bytecode{
                luau_compile(source.data(), source.size(), &options, &bytecodeSize), &std::free};
            if (!bytecode) throw std::bad_alloc{};

            lua_State *thread = lua_newthread(state);
            luaL_sandboxthread(thread);
            const std::string chunkName = "@" + name;
            chunkContexts[chunkName] = scriptRunContext(source);
            lua_pushcfunction(thread, errorHandler, "York.traceError");
            int status = luau_load(thread, chunkName.c_str(), bytecode.get(), bytecodeSize, 0);
            if (status == LUA_OK) {
                registerChunk(thread, name);
                running = true;
                deadline = std::chrono::steady_clock::now() + loadBudget();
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

        // Runs precompiled bytecode on a sandboxed module thread and caches the
        // result, keyed by the module name (packed game: no source, no disk).
        int loadModuleFromBytecode(lua_State *thread, const std::string &key) {
            if (!getModuleCache(thread))
                throw std::runtime_error("module cache is unavailable");
            lua_getfield(thread, -1, key.c_str());
            if (!lua_isnil(thread, -1)) {
                lua_remove(thread, -2);
                return 1;
            }
            lua_pop(thread, 2);

            if (std::find(loading.begin(), loading.end(), key) != loading.end())
                throw std::runtime_error("cyclic require of '" + key + "'");
            const auto bytecode = bytecodeProvider(key);
            if (!bytecode)
                throw std::runtime_error("module not found in game data: " + key);

            lua_State *module = lua_newthread(thread);
            luaL_sandboxthread(module);
            const std::string chunkName = "@" + key;
            lua_pushcfunction(module, errorHandler, "York.traceError");
            int status = luau_load(module, chunkName.c_str(), bytecode->data(), bytecode->size(), 0);
            if (status == LUA_OK)
                registerChunk(module, key);

            const bool nested = running;
            if (!nested) {
                running = true;
                deadline = std::chrono::steady_clock::now() + loadBudget();
            }
            loading.push_back(key);
            if (status == LUA_OK)
                status = lua_pcall(module, 0, 1, 1);
            loading.pop_back();
            if (!nested) running = false;

            if (status != LUA_OK) {
                const char *message = lua_tostring(module, -1);
                std::string error = message ? message : "unknown module error";
                lua_pop(thread, 1);
                throw std::runtime_error("module '" + key + "': " + error);
            }
            if (lua_isnil(module, -1)) {
                lua_pop(module, 1);
                lua_pushboolean(module, true);
            }
            lua_xmove(module, thread, 1);
            lua_remove(thread, -2);
            if (!getModuleCache(thread))
                throw std::runtime_error("module cache is unavailable");
            lua_pushvalue(thread, -2);
            lua_setfield(thread, -2, key.c_str());
            lua_pop(thread, 1);
            return 1;
        }

        std::string executeBytecode(std::string_view bytecode, std::string_view name) {
            if (running) throw std::logic_error("Luau runtime cannot execute recursively");
            seal();
            const std::string chunkName = "@" + std::string{name.empty() ? "main.luau" : name};
            lua_State *thread = lua_newthread(state);
            luaL_sandboxthread(thread);
            lua_pushcfunction(thread, errorHandler, "York.traceError");
            int status = luau_load(thread, chunkName.c_str(), bytecode.data(), bytecode.size(), 0);
            if (status == LUA_OK) {
                registerChunk(thread, std::string{name});
                running = true;
                deadline = std::chrono::steady_clock::now() + loadBudget();
                status = lua_pcall(thread, 0, 0, 1);
                running = false;
            }
            std::string error;
            if (status != LUA_OK) {
                const char *message = lua_tostring(thread, -1);
                error = message ? message : "unknown Luau error";
            }
            lua_pop(state, 1);
            return error;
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

        // Request like "rig" / "controller/getup" normalised to a pack module
        // name ("rig.luau" / "controller/getup.luau").
        [[nodiscard]] static std::string moduleKey(std::string_view request) {
            std::filesystem::path relative{std::string{request}};
            if (relative.extension() != ".luau")
                relative += ".luau";
            return relative.generic_string();
        }

        struct BuiltinModule {
            std::string source;
            std::function<void(lua_State *)> push;
        };

        [[nodiscard]] static std::string builtinName(std::string_view request) {
            std::string name{request};
            if (name.ends_with(".luau")) name.resize(name.size() - 5);
            return name;
        }

        // An engine-provided module: cached under "builtin:<name>" so it can
        // never alias a project file of the same name.
        int loadBuiltin(lua_State *thread, const std::string &name, const BuiltinModule &builtin) {
            const std::string key = "builtin:" + name;
            if (!getModuleCache(thread))
                throw std::runtime_error("module cache is unavailable");
            lua_getfield(thread, -1, key.c_str());
            if (!lua_isnil(thread, -1)) {
                lua_remove(thread, -2);
                return 1;
            }
            lua_pop(thread, 2);

            if (builtin.push) {
                const int top = lua_gettop(thread);
                builtin.push(thread);
                if (lua_gettop(thread) != top + 1)
                    throw std::logic_error("native module '" + name + "' must push exactly one value");
            } else {
                if (std::find(loading.begin(), loading.end(), key) != loading.end())
                    throw std::runtime_error("cyclic require of '" + name + "'");
                lua_CompileOptions options = compileOptions();
                size_t bytecodeSize = 0;
                std::unique_ptr<char, decltype(&std::free)> bytecode{
                    luau_compile(builtin.source.data(), builtin.source.size(), &options, &bytecodeSize),
                    &std::free};
                if (!bytecode) throw std::bad_alloc{};
                lua_State *module = lua_newthread(thread);
                luaL_sandboxthread(module);
                const std::string chunkName = "@" + name;
                lua_pushcfunction(module, errorHandler, "York.traceError");
                int status = luau_load(module, chunkName.c_str(), bytecode.get(), bytecodeSize, 0);
                if (status == LUA_OK)
                    registerChunk(module, name);
                const bool nested = running;
                if (!nested) {
                    running = true;
                    deadline = std::chrono::steady_clock::now() + loadBudget();
                }
                loading.push_back(key);
                if (status == LUA_OK)
                    status = lua_pcall(module, 0, 1, 1);
                loading.pop_back();
                if (!nested) running = false;
                if (status != LUA_OK) {
                    const char *message = lua_tostring(module, -1);
                    std::string error = message ? message : "unknown module error";
                    lua_pop(thread, 1);
                    throw std::runtime_error("module '" + name + "': " + error);
                }
                if (lua_isnil(module, -1)) {
                    lua_pop(module, 1);
                    lua_pushboolean(module, true);
                }
                lua_xmove(module, thread, 1);
                lua_remove(thread, -2);
            }
            if (!getModuleCache(thread))
                throw std::runtime_error("module cache is unavailable");
            lua_pushvalue(thread, -2);
            lua_setfield(thread, -2, key.c_str());
            lua_pop(thread, 1);
            return 1;
        }

        int loadModule(lua_State *thread, std::string_view request) {
            if (const auto builtin = builtins.find(builtinName(request)); builtin != builtins.end())
                return loadBuiltin(thread, builtin->first, builtin->second);
            if (bytecodeProvider)
                return loadModuleFromBytecode(thread, moduleKey(request));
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
            // A script may only be required by a launch its context runs in, so
            // a server-only build cannot pull in client logic by accident. A
            // local game runs every context, so this never fires there.
            if (const RunContext context = scriptRunContext(source); !runsIn(context, activeContexts))
                throw std::runtime_error("'" + location.name + "' is " + std::string{runContextName(context)} +
                                         "-only and cannot be required in this run");
            lua_CompileOptions options = compileOptions();
            size_t bytecodeSize = 0;
            std::unique_ptr<char, decltype(&std::free)> bytecode{
                luau_compile(source.data(), source.size(), &options, &bytecodeSize), &std::free};
            if (!bytecode) throw std::bad_alloc{};

            lua_State *module = lua_newthread(thread);
            luaL_sandboxthread(module);
            const std::string chunkName = "@" + location.name;
            chunkContexts[chunkName] = scriptRunContext(source);
            lua_pushcfunction(module, errorHandler, "York.traceError");
            int status = luau_load(module, chunkName.c_str(), bytecode.get(), bytecodeSize, 0);
            if (status == LUA_OK)
                registerChunk(module, location.name);

            const bool nested = running;
            if (!nested) {
                running = true;
                deadline = std::chrono::steady_clock::now() + loadBudget();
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

        void setShell(ShellService &service) {
            if (!bridge)
                throw std::logic_error("Luau ShellService requires a World-backed runtime");
            if (sealed)
                throw std::logic_error("game services must be published before the first script executes");
            scripting::detail::installShellService(state, service);
        }

        void setLoading(LoadingService &service) {
            if (!bridge)
                throw std::logic_error("Luau Loading requires a World-backed runtime");
            if (sealed)
                throw std::logic_error("game services must be published before the first script executes");
            loadingBridge = std::make_unique<LoadingBridge>(state, service,
                [this](int reference, const scripting::detail::PushArguments &arguments) { return invoke(reference, arguments); });
            loadingBridge->install();
        }

        void setAssets(AssetService &service) {
            if (!bridge || !tasks)
                throw std::logic_error("Luau Assets requires a World-backed runtime");
            if (sealed)
                throw std::logic_error("game services must be published before the first script executes");
            assetBridge = std::make_unique<AssetBridge>(state, service,
                [this](int reference, const scripting::detail::PushArguments &arguments) { return invoke(reference, arguments); },
                *tasks);
            assetBridge->install();
        }

        void setNetwork(NetworkService &service) {
            if (!bridge || !tasks)
                throw std::logic_error("Luau networking requires a World-backed runtime");
            netService = &service;
            bridge->setWriteGuard([this](lua_State *L, Instance &instance) { return writeDenied(L, instance); });
            bridge->setCreateHook([this](lua_State *L, Instance &instance) {
                if (callerContext(L) != RunContext::Client) return;
                clientMade->insert(&instance);
                instance.Destroying.connect([weak = std::weak_ptr{clientMade}](Instance *gone) {
                    if (const auto set = weak.lock()) set->erase(gone);
                });
            });
            if (sealed)
                throw std::logic_error("game services must be published before the first script executes");
            networkBridge = std::make_unique<NetworkBridge>(state, service,
                [this](int reference, const scripting::detail::PushArguments &arguments) { return invoke(reference, arguments); },
                [this](int reference, const scripting::detail::PushArguments &arguments, const std::function<void(lua_State *)> &read) {
                    return invoke(reference, arguments, &read);
                },
                *tasks,
                NetworkBridge::InstanceAccess{
                    [this](lua_State *S, Instance *i) { bridge->pushInstance(S, i); },
                    [](lua_State *S, int index) { return InstanceBridge::instanceAt(S, index); }});
            networkBridge->install();
        }

        void setGraphics(GraphicsService &service) {
            if (!bridge)
                throw std::logic_error("Luau graphics settings require a World-backed runtime");
            if (sealed)
                throw std::logic_error("game services must be published before the first script executes");
            scripting::detail::installGraphicsService(state, service);
        }

        void setAudio(AudioService &service) {
            if (!audioBridge)
                throw std::logic_error("Luau audio requires a World-backed runtime");
            if (sealed)
                throw std::logic_error("game services must be published before the first script executes");
            audioBridge->install(service);
        }

        void setUi(UiService &service) {
            if (!uiBridge)
                throw std::logic_error("Luau UI requires a World-backed runtime");
            if (sealed)
                throw std::logic_error("game services must be published before the first script executes");
            uiBridge->install(service);
        }

        void setSceneLoader(std::function<void(std::string_view)> request) {
            if (!bridge)
                throw std::logic_error("Luau scene loading requires a World-backed runtime");
            if (sealed)
                throw std::logic_error("game services must be published before the first script executes");
            sceneRequest = std::move(request);
            lua_newtable(state);
            lua_pushlightuserdata(state, this);
            lua_pushcclosure(state, [](lua_State *thread) -> int {
                auto *runtime = static_cast<Impl *>(lua_tolightuserdata(thread, lua_upvalueindex(1)));
                const int argument = lua_istable(thread, 1) ? 2 : 1;
                size_t length = 0;
                const char *name = luaL_checklstring(thread, argument, &length);
                try {
                    runtime->sceneRequest(std::string_view{name, length});
                } catch (const std::exception &error) {
                    luaL_error(thread, "%s", error.what());
                }
                return 0;
            }, "LoadScene", 1);
            lua_setfield(state, -2, "LoadScene");
            lua_setreadonly(state, -1, true);
            lua_getglobal(state, "game");
            lua_pushvalue(state, -2);
            lua_setfield(state, -2, "SceneService");
            lua_pop(state, 2);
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


        // ---- debugger --------------------------------------------------------

        enum class StepMode { None, Over, Into, Out };

        [[nodiscard]] bool steppingArmed() const {
            return debugHost != nullptr && (breakpointCount > 0 || stepMode != StepMode::None);
        }

        // pcall message handler for every script entry point. Lua runs it at
        // the throw, before the stack unwinds, so this is where "stop on
        // unhandled error" can still show the failing frame and its locals.
        static int errorHandler(lua_State *thread) {
            auto *runtime = static_cast<Impl *>(lua_callbacks(thread)->userdata);
            if (runtime != nullptr && runtime->breakOnError && runtime->debugHost != nullptr && !runtime->inPause) {
                const char *message = lua_tostring(thread, 1);
                runtime->stepMode = StepMode::None;
                runtime->pause(thread, LuauPauseReason::Error, message ? message : "unknown Luau error");
            }
            return traceError(thread);
        }

        void installDebugCallbacks() {
            lua_Callbacks *callbacks = lua_callbacks(state);
            callbacks->debugbreak = [](lua_State *thread, lua_Debug *) {
                auto *runtime = static_cast<Impl *>(lua_callbacks(thread)->userdata);
                runtime->stepMode = StepMode::None;
                runtime->pause(thread, LuauPauseReason::Breakpoint, {});
            };
            callbacks->debugstep = [](lua_State *thread, lua_Debug *) {
                auto *runtime = static_cast<Impl *>(lua_callbacks(thread)->userdata);
                if (runtime->stepMode == StepMode::None || runtime->inPause)
                    return;
                runtime->onStep(thread);
            };
            callbacks->debugprotectederror = [](lua_State *thread) {
                auto *runtime = static_cast<Impl *>(lua_callbacks(thread)->userdata);
                if (!runtime->breakOnError || runtime->debugHost == nullptr || runtime->inPause)
                    return;
                const char *message = lua_isstring(thread, -1) ? lua_tostring(thread, -1) : "error";
                runtime->stepMode = StepMode::None;
                runtime->pause(thread, LuauPauseReason::Error, message ? message : "error");
            };
            // Single stepping is picked when a thread starts executing, so the
            // only way to step later is to arm threads as they are created.
            callbacks->userthread = [](lua_State *parent, lua_State *thread) {
                if (parent == nullptr)
                    return;
                auto *runtime = static_cast<Impl *>(lua_callbacks(thread)->userdata);
                if (runtime != nullptr && runtime->steppingArmed())
                    lua_singlestep(thread, 1);
            };
        }

        // A script's first run builds whole maps, on machines of any speed; its
        // callbacks later run every frame. Only the latter are kept short.
        [[nodiscard]] std::chrono::milliseconds loadBudget() const {
            return debugHost != nullptr ? budget : budget * 15;
        }

        void registerChunk(lua_State *thread, const std::string &source) {
            // Keep the chunk's function so breakpoints toggled later reach it.
            lua_pushvalue(thread, -1);
            const int reference = lua_ref(thread, -1);
            lua_pop(thread, 1);
            loadedChunks.emplace_back(source, reference);
            // To machine code, unless a debugger is there to step through it.
            // What cannot be compiled stays interpreted, with the same results.
            if (native && debugHost == nullptr) luau_codegen_compile(thread, -1);
            if (const auto found = breakpoints.find(source); found != breakpoints.end())
                for (const int line : found->second)
                    lua_breakpoint(thread, -1, line, 1);
        }

        void setBreakpoints(std::string_view source, std::vector<int> lines) {
            const std::string key{source};
            std::set<int> next(lines.begin(), lines.end());
            std::set<int> previous;
            if (const auto found = breakpoints.find(key); found != breakpoints.end())
                previous = found->second;
            for (const auto &[chunkSource, reference] : loadedChunks) {
                if (chunkSource != key)
                    continue;
                lua_getref(state, reference);
                for (const int line : previous)
                    if (!next.contains(line)) lua_breakpoint(state, -1, line, 0);
                for (const int line : next)
                    if (!previous.contains(line)) lua_breakpoint(state, -1, line, 1);
                lua_pop(state, 1);
            }
            breakpointCount -= previous.size();
            breakpointCount += next.size();
            if (next.empty()) breakpoints.erase(key);
            else breakpoints[key] = std::move(next);
        }

        void onStep(lua_State *thread) {
            lua_Debug info{};
            if (!lua_getinfo(thread, 0, "sl", &info) || (info.what && std::strcmp(info.what, "C") == 0))
                return;
            const int depth = lua_stackdepth(thread);
            const int line = info.currentline;
            switch (stepMode) {
                case StepMode::None:
                    return;
                case StepMode::Into:
                    if (thread == stepThread && line == stepLine && depth == stepDepth)
                        return;
                    break;
                case StepMode::Over:
                    if (thread != stepThread || depth > stepDepth || (depth == stepDepth && line == stepLine))
                        return;
                    break;
                case StepMode::Out:
                    if (thread != stepThread || depth >= stepDepth)
                        return;
                    break;
            }
            stepMode = StepMode::None;
            pause(thread, LuauPauseReason::Step, {});
        }

        // Display text for the value at `index`; never raises (a broken
        // __tostring must not unwind out of a debug hook).
        [[nodiscard]] static std::string displayValue(lua_State *thread, int index) {
            index = lua_absindex(thread, index);
            switch (lua_type(thread, index)) {
                case LUA_TNIL: return "nil";
                case LUA_TBOOLEAN: return lua_toboolean(thread, index) ? "true" : "false";
                case LUA_TNUMBER: {
                    size_t length = 0;
                    const char *text = lua_tolstring(thread, index, &length);
                    return {text, length};
                }
                case LUA_TSTRING: {
                    size_t length = 0;
                    const char *text = lua_tolstring(thread, index, &length);
                    std::string shown{text, std::min<size_t>(length, 200)};
                    if (length > 200) shown += "...";
                    return "\"" + shown + "\"";
                }
                default:
                    break;
            }
            lua_pushcfunction(thread, [](lua_State *inner) -> int {
                size_t length = 0;
                const char *text = luaL_tolstring(inner, 1, &length);
                lua_pushlstring(inner, text, length);
                return 1;
            }, "York.debugToString");
            lua_pushvalue(thread, index);
            std::string shown = luaL_typename(thread, index);
            if (lua_pcall(thread, 1, 1, 0) == LUA_OK) {
                size_t length = 0;
                const char *text = lua_tolstring(thread, -1, &length);
                if (text) shown.assign(text, length);
            }
            lua_pop(thread, 1);
            return shown;
        }

        [[nodiscard]] static LuauVariable describe(lua_State *thread, int index, std::string name, const int depth) {
            index = lua_absindex(thread, index);
            LuauVariable variable{
                .name = std::move(name),
                .type = luaL_typename(thread, index),
                .value = displayValue(thread, index),
            };
            if (lua_type(thread, index) == LUA_TTABLE && depth > 0) {
                int count = 0;
                lua_pushnil(thread);
                while (lua_next(thread, index) != 0) {
                    if (count++ < 64) {
                        const std::string key = lua_type(thread, -2) == LUA_TSTRING
                            ? std::string{lua_tostring(thread, -2)}
                            : "[" + displayValue(thread, -2) + "]";
                        variable.children.push_back(describe(thread, -1, key, depth - 1));
                    }
                    lua_pop(thread, 1);
                }
                variable.value = "table (" + std::to_string(count) + (count == 1 ? " entry)" : " entries)");
            }
            return variable;
        }

        [[nodiscard]] LuauPause capture(lua_State *thread, const LuauPauseReason reason, std::string message) {
            LuauPause pause{.reason = reason, .message = std::move(message)};
            pausedLevels.clear();
            lua_Debug info{};
            for (int level = 0; lua_getinfo(thread, level, "sln", &info); ++level) {
                if (info.what && std::strcmp(info.what, "C") == 0)
                    continue;
                LuauStackFrame frame;
                frame.source = info.source ? info.source : "?";
                if (!frame.source.empty() && (frame.source.front() == '@' || frame.source.front() == '='))
                    frame.source.erase(0, 1);
                // Luau reports every Lua frame as "Lua" and leaves the main
                // chunk and anonymous functions unnamed alike, so those are
                // labelled by where they are defined.
                frame.function = info.name ? info.name
                    : "anonymous (line " + std::to_string(info.linedefined) + ")";
                frame.line = info.currentline;
                for (int n = 1;; ++n) {
                    const char *localName = lua_getlocal(thread, level, n);
                    if (localName == nullptr)
                        break;
                    // Compiler temporaries are named "(...)".
                    if (localName[0] != '(')
                        frame.locals.push_back(describe(thread, -1, localName, 1));
                    lua_pop(thread, 1);
                }
                pause.frames.push_back(std::move(frame));
                pausedLevels.push_back(level);
            }
            return pause;
        }

        void pause(lua_State *thread, const LuauPauseReason reason, std::string message) {
            if (inPause || debugHost == nullptr)
                return;
            inPause = true;
            pausedThread = thread;
            const auto pausedAt = std::chrono::steady_clock::now();
            const auto remaining = deadline - pausedAt;
            const LuauPause info = capture(thread, reason, std::move(message));
            LuauResume resume = LuauResume::Continue;
            try {
                resume = debugHost->paused(info);
            } catch (...) {
                // A failing host must not leave the VM believing it is still
                // paused (every later pause and evaluate would be refused).
                deadline = std::chrono::steady_clock::now() + remaining;
                inPause = false;
                pausedThread = nullptr;
                stepMode = StepMode::None;
                throw;
            }
            // Time spent paused never counts against the execution budget.
            deadline = std::chrono::steady_clock::now() + remaining;
            inPause = false;
            pausedThread = nullptr;

            stepThread = thread;
            stepDepth = lua_stackdepth(thread);
            stepLine = info.frames.empty() ? 0 : info.frames.front().line;
            switch (resume) {
                case LuauResume::Continue: stepMode = StepMode::None; break;
                case LuauResume::StepOver: stepMode = StepMode::Over; break;
                case LuauResume::StepInto: stepMode = StepMode::Into; break;
                case LuauResume::StepOut: stepMode = StepMode::Out; break;
            }
            if (stepMode != StepMode::None)
                lua_singlestep(thread, 1);
        }

        [[nodiscard]] std::string evaluate(std::string_view expression, const int frame) {
            if (!inPause || pausedThread == nullptr)
                return "error: evaluation needs a paused script";
            if (frame < 0 || static_cast<size_t>(frame) >= pausedLevels.size())
                return "error: no such stack frame";
            const int level = pausedLevels[static_cast<size_t>(frame)];
            lua_State *paused = pausedThread;

            lua_State *thread = lua_newthread(state);
            // Environment: the frame's locals, falling back to its globals.
            lua_newtable(thread);
            const int environment = lua_gettop(thread);
            for (int n = 1;; ++n) {
                const char *localName = lua_getlocal(paused, level, n);
                if (localName == nullptr)
                    break;
                if (localName[0] == '(') {
                    lua_pop(paused, 1);
                    continue;
                }
                const std::string key{localName};
                lua_xmove(paused, thread, 1);
                lua_setfield(thread, environment, key.c_str());
            }
            lua_newtable(thread);
            lua_Debug info{};
            if (lua_getinfo(paused, level, "f", &info)) {
                lua_getfenv(paused, -1);
                lua_xmove(paused, thread, 1);
                lua_pop(paused, 1);
            } else {
                lua_pushvalue(thread, LUA_GLOBALSINDEX);
            }
            lua_setfield(thread, -2, "__index");
            lua_setmetatable(thread, environment);

            // Try as an expression first, then as a statement.
            std::string result;
            for (const std::string &candidate : {"return " + std::string{expression}, std::string{expression}}) {
                lua_CompileOptions options = compileOptions();
                size_t bytecodeSize = 0;
                std::unique_ptr<char, decltype(&std::free)> bytecode{
                    luau_compile(candidate.data(), candidate.size(), &options, &bytecodeSize), &std::free};
                if (!bytecode)
                    break;
                if (luau_load(thread, "=console", bytecode.get(), bytecodeSize, environment) != LUA_OK) {
                    result = "error: " + std::string{lua_tostring(thread, -1) ? lua_tostring(thread, -1) : "syntax"};
                    lua_pop(thread, 1);
                    continue;
                }
                const auto savedDeadline = deadline;
                deadline = std::chrono::steady_clock::now() + budget;
                const int base = lua_gettop(thread) - 1;
                const int status = lua_pcall(thread, 0, LUA_MULTRET, 0);
                deadline = savedDeadline;
                if (status != LUA_OK) {
                    result = "error: " + displayValue(thread, -1);
                    lua_settop(thread, base);
                    break;
                }
                result.clear();
                for (int index = base + 1; index <= lua_gettop(thread); ++index) {
                    if (!result.empty()) result += ", ";
                    result += displayValue(thread, index);
                }
                if (result.empty()) result = "nil";
                lua_settop(thread, base);
                break;
            }
            lua_pop(state, 1); // the evaluation thread
            return result;
        }

        lua_State *state{};
        std::unique_ptr<InstanceBridge> bridge;
        std::unique_ptr<RunServiceBridge> runService;
        std::unique_ptr<InputServiceBridge> inputBridge;
        std::unique_ptr<AudioServiceBridge> audioBridge;
        std::unique_ptr<NetworkBridge> networkBridge;
        std::unique_ptr<LoadingBridge> loadingBridge;
        std::unique_ptr<AssetBridge> assetBridge;
        std::unique_ptr<AnimationBridge> animationBridge;
        std::unique_ptr<UiBridge> uiBridge;
        std::unique_ptr<scripting::detail::TaskScheduler> tasks;
        std::chrono::milliseconds budget;
        std::chrono::steady_clock::time_point deadline{};
        std::uint32_t interruptCount{};
        bool native{};
        bool running{};
        bool sealed{};
        unsigned callbackDepth{};
        std::filesystem::path moduleRoot;
        // Contexts live for this launch. Local (all) by default, so a game run
        // from the editor executes every script regardless of its context.
        RunContextMask activeContexts{RunContextMask::Local};
        bool strictNet{true};
        NetworkService *netService{nullptr};
        // Instances created by client-context scripts. Shared so a Destroying handler that outlives the runtime stays safe.
        std::shared_ptr<std::unordered_set<const Instance *>> clientMade = std::make_shared<std::unordered_set<const Instance *>>();
        std::unordered_map<std::string, RunContext> chunkContexts;   // "@name" -> the script's declared context (text sources only)

        // Which context the Lua function currently writing belongs to; Shared when it is unknown (packed bytecode).
        RunContext callerContext(lua_State *L) {
            lua_Debug ar;
            if (lua_getinfo(L, 1, "s", &ar) && ar.source != nullptr)
                if (const auto it = chunkContexts.find(ar.source); it != chunkContexts.end()) return it->second;
            return RunContext::Shared;
        }
        std::string writeDenied(lua_State *L, Instance &instance) {
            if (!strictNet || netService == nullptr || !netService->running()) return {};
            if (clientMade->contains(&instance)) return {};   // the client's own: nobody else has it
            const auto role = netService->role();
            if (role == NetworkService::Role::Server) return {};
            // Only a client's script can be refused below. Asked first: this runs for every
            // write, and a game played alone then never has to follow what is replicated.
            if (role != NetworkService::Role::Client && callerContext(L) != RunContext::Client) return {};
            if (!netService->isReplicated(instance) || netService->ownsInstance(instance)) return {};
            if (role == NetworkService::Role::Client)
                return "strict net mode: this instance belongs to the server; a client may only change what it owns (see Net:SetNetworkOwner)";
            return "strict net mode: a client script may not change a server-owned instance; do it from a server script or send a Net event";
        }
        std::vector<std::string> loading;
        std::function<void(std::string_view)> printHandler;
        std::function<void(std::string_view)> warnHandler;
        std::function<void(std::string_view)> sceneRequest;
        std::function<std::optional<std::string>(std::string_view)> bytecodeProvider;
        std::map<std::string, BuiltinModule, std::less<>> builtins;

        LuauDebugHost *debugHost{};
        std::map<std::string, std::set<int>, std::less<>> breakpoints;
        std::size_t breakpointCount{};
        std::vector<std::pair<std::string, int>> loadedChunks;
        bool breakOnError{};
        std::atomic<bool> pauseRequested{};
        bool inPause{};
        lua_State *pausedThread{};
        std::vector<int> pausedLevels;
        StepMode stepMode{StepMode::None};
        lua_State *stepThread{};
        int stepDepth{};
        int stepLine{};
    };

    LuauRuntime::LuauRuntime(std::chrono::milliseconds budget) : impl_{std::make_unique<Impl>(nullptr, nullptr, budget)} {}
    const char *const *luauMutableGlobals() {
        // `game` reaches live engine state (game.World.GlobalWind,
        // game.Camera.FieldOfView). In a sandboxed environment Luau would
        // otherwise resolve such chains once, when a chunk loads, and keep
        // that value for good.
        static const char *const globals[]{"game", nullptr};
        return globals;
    }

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

    void LuauRuntime::setStrictNet(const bool strict) { impl_->strictNet = strict; }
    bool LuauRuntime::isClientMade(const Instance &instance) const { return impl_->clientMade->contains(&instance); }

    void LuauRuntime::setActiveContexts(const RunContextMask contexts) {
        impl_->activeContexts = contexts;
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

    void LuauRuntime::setWarnHandler(std::function<void(std::string_view)> handler) {
        impl_->warnHandler = std::move(handler);
    }

    void LuauRuntime::setShell(ShellService &service) { impl_->setShell(service); }
    void LuauRuntime::setLoading(LoadingService &service) { impl_->setLoading(service); }
    void LuauRuntime::setAssets(AssetService &service) { impl_->setAssets(service); }

    void LuauRuntime::setNetwork(NetworkService &service) { impl_->setNetwork(service); }

    void LuauRuntime::setGraphics(GraphicsService &service) {
        impl_->setGraphics(service);
    }

    void LuauRuntime::setAudio(AudioService &service) {
        impl_->setAudio(service);
    }

    void LuauRuntime::setAnimationClips(std::function<std::shared_ptr<const AnimationClip>(std::string_view)> resolver) {
        if (!impl_->animationBridge)
            throw std::logic_error("Luau animation requires a World-backed runtime");
        impl_->animationBridge->setClipResolver(std::move(resolver));
    }

    void LuauRuntime::setWoundSheets(
        std::function<std::shared_ptr<const render::WoundSheet>(std::string_view, std::string_view)> resolver) {
        if (!impl_->animationBridge)
            throw std::logic_error("Luau animation requires a World-backed runtime");
        impl_->animationBridge->setWoundResolver(std::move(resolver));
    }

    void LuauRuntime::setMotionDatabases(std::function<std::shared_ptr<const MotionDatabase>(std::string_view)> resolver) {
        if (!impl_->animationBridge)
            throw std::logic_error("Luau animation requires a World-backed runtime");
        impl_->animationBridge->setMotionResolver(std::move(resolver));
    }

    void LuauRuntime::setPropertyContext(reflection::PropertyContext context) {
        if (!impl_->bridge)
            throw std::logic_error("Luau properties require a World-backed runtime");
        impl_->bridge->setPropertyContext(std::move(context));
    }

    void LuauRuntime::setUi(UiService &service) {
        impl_->setUi(service);
    }

    void LuauRuntime::setSceneLoader(std::function<void(std::string_view)> request) {
        impl_->setSceneLoader(std::move(request));
    }

    void LuauRuntime::setFileSystem(FileSystemService &service) {
        impl_->setFileSystem(service);
    }

    void LuauRuntime::setCamera(CameraInstance &camera) {
        impl_->setCamera(camera);
    }

    void LuauRuntime::setPrintHandler(std::function<void(std::string_view)> handler) {
        impl_->printHandler = std::move(handler);
    }

    void LuauRuntime::addBuiltinModule(std::string name, std::string source) {
        impl_->builtins[impl_->builtinName(name)] = {.source = std::move(source), .push = {}};
    }

    void LuauRuntime::addNativeModule(std::string name, std::function<void(lua_State *)> push) {
        impl_->builtins[impl_->builtinName(name)] = {.source = {}, .push = std::move(push)};
    }

    void LuauRuntime::setBytecodeProvider(std::function<std::optional<std::string>(std::string_view)> provider) {
        impl_->bytecodeProvider = std::move(provider);
    }

    std::string LuauRuntime::executeBytecode(std::string_view bytecode, std::string_view name) {
        return impl_->executeBytecode(bytecode, name);
    }

    void LuauRuntime::setDebugHost(LuauDebugHost *host) {
        impl_->debugHost = host;
        if (host == nullptr)
            impl_->stepMode = Impl::StepMode::None;
    }

    void LuauRuntime::setBreakpoints(std::string_view source, std::vector<int> lines) {
        impl_->setBreakpoints(source, std::move(lines));
    }

    void LuauRuntime::setBreakOnError(const bool enabled) {
        impl_->breakOnError = enabled;
    }

    void LuauRuntime::requestPause() {
        impl_->pauseRequested = true;
    }

    std::string LuauRuntime::evaluate(std::string_view expression, const int frame) {
        return impl_->evaluate(expression, frame);
    }

    void LuauRuntime::heartbeat(float deltaSeconds) {
        if (!std::isfinite(deltaSeconds) || deltaSeconds < 0.0f)
            throw std::invalid_argument("invalid Heartbeat delta");
        // Waiting task threads resume before RunService.Heartbeat listeners.
        if (impl_->tasks) impl_->tasks->tick(deltaSeconds);
        if (impl_->runService) impl_->runService->heartbeat(deltaSeconds);
    }

    void LuauRuntime::preRender(float deltaSeconds) {
        if (!std::isfinite(deltaSeconds) || deltaSeconds < 0.0f)
            throw std::invalid_argument("invalid PreRender delta");
        if (impl_->runService) impl_->runService->preRender(deltaSeconds);
    }

    std::vector<std::string> LuauRuntime::takeDiagnostics() {
        std::vector<std::string> diagnostics;
        const auto append = [&diagnostics](std::vector<std::string> next) {
            diagnostics.insert(diagnostics.end(),
                std::make_move_iterator(next.begin()), std::make_move_iterator(next.end()));
        };
        if (impl_->runService) append(impl_->runService->takeDiagnostics());
        if (impl_->inputBridge) append(impl_->inputBridge->takeDiagnostics());
        if (impl_->audioBridge) append(impl_->audioBridge->takeDiagnostics());
        if (impl_->networkBridge) append(impl_->networkBridge->takeDiagnostics());
        if (impl_->loadingBridge) append(impl_->loadingBridge->takeDiagnostics());
        if (impl_->assetBridge) append(impl_->assetBridge->takeDiagnostics());
        if (impl_->animationBridge) append(impl_->animationBridge->takeDiagnostics());
        if (impl_->uiBridge) append(impl_->uiBridge->takeDiagnostics());
        if (impl_->tasks) append(impl_->tasks->takeDiagnostics());
        return diagnostics;
    }
}
