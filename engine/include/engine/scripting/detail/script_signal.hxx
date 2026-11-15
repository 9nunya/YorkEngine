#ifndef YORK_ENGINE_SCRIPTING_SCRIPT_SIGNAL_HXX
#define YORK_ENGINE_SCRIPTING_SCRIPT_SIGNAL_HXX

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "lua.h"

namespace york::engine::scripting::detail {
    // PushArguments returns the number of values it placed on the thread stack.
    using PushArguments = std::function<int(lua_State *)>;
    // InvokeCallback calls a registry-held Luau function under the runtime's
    // execution budget. An empty string means success.
    using InvokeCallback = std::function<std::string(int, const PushArguments &)>;

    struct Slot {
        lua_State *state{};
        int reference{LUA_NOREF};

        void disconnect();
    };

    struct Signal {
        lua_State *state{};
        bool alive{true};
        std::vector<std::shared_ptr<Slot>> slots;
    };

    // Installs York.RunSignal and York.Connection metatables. Safe to call for
    // every service bridge because existing metatables are reused.
    void installSignalMetatables(lua_State *state);
    void pushSignal(lua_State *state, const std::shared_ptr<Signal> &signal);
    // Disconnects every listener and prevents new connections.
    void invalidateSignal(Signal &signal);
    // Delivers one event to a snapshot of the listeners. Callback errors are
    // appended to diagnostics and the failing connection is disconnected.
    void dispatchSignal(Signal &signal, const InvokeCallback &invoke,
                        const PushArguments &arguments, std::vector<std::string> &diagnostics);
}

#endif // YORK_ENGINE_SCRIPTING_SCRIPT_SIGNAL_HXX
