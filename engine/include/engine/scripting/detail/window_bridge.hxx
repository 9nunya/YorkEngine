#ifndef YORK_ENGINE_SCRIPTING_WINDOW_BRIDGE_HXX
#define YORK_ENGINE_SCRIPTING_WINDOW_BRIDGE_HXX

struct lua_State;

namespace york::engine {
    class WindowService;

    namespace scripting::detail {
        // Publishes game.WindowService. The service must outlive the VM.
        void installWindowService(lua_State *state, WindowService &service);
    }
}

#endif // YORK_ENGINE_SCRIPTING_WINDOW_BRIDGE_HXX
