#ifndef YORK_ENGINE_SCRIPTING_SHELL_BRIDGE_HXX
#define YORK_ENGINE_SCRIPTING_SHELL_BRIDGE_HXX

struct lua_State;

namespace york::engine {
    class ShellService;

    namespace scripting::detail {
        // Publishes game.ShellService. The service must outlive the VM.
        void installShellService(lua_State *state, ShellService &service);
    }
}

#endif // YORK_ENGINE_SCRIPTING_SHELL_BRIDGE_HXX
