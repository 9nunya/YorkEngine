#ifndef YORK_ENGINE_SCRIPTING_NETWORK_BRIDGE_HXX
#define YORK_ENGINE_SCRIPTING_NETWORK_BRIDGE_HXX

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "engine/scripting/detail/script_signal.hxx"

struct lua_State;

namespace york::engine {
    class Instance;
    class NetworkService;
    namespace scripting::detail { class TaskScheduler; }

    // game.Net: typed packets, players, kicking and replication controls for scripts.
    class NetworkBridge {
    public:
        using Invoke = scripting::detail::InvokeCallback;
        // Calls a handler and hands its return value (top of the thread's stack) to `read`.
        using InvokeReading = std::function<std::string(int, const scripting::detail::PushArguments &,
                                                        const std::function<void(lua_State *)> &)>;
        struct InstanceAccess {
            std::function<void(lua_State *, Instance *)> push;
            std::function<Instance *(lua_State *, int)> at;
        };
        NetworkBridge(lua_State *state, NetworkService &service, Invoke invoke, InvokeReading invokeReading,
                      scripting::detail::TaskScheduler &tasks, InstanceAccess instances);
        ~NetworkBridge();
        NetworkBridge(const NetworkBridge &) = delete;
        NetworkBridge &operator=(const NetworkBridge &) = delete;
        void install();
        [[nodiscard]] std::vector<std::string> takeDiagnostics();
    private:
        class Impl;
        std::unique_ptr<Impl> impl_;
    };
}

#endif // YORK_ENGINE_SCRIPTING_NETWORK_BRIDGE_HXX
