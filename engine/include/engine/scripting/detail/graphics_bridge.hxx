#ifndef YORK_ENGINE_SCRIPTING_GRAPHICS_BRIDGE_HXX
#define YORK_ENGINE_SCRIPTING_GRAPHICS_BRIDGE_HXX

struct lua_State;

namespace york::engine {
    class GraphicsService;

    namespace scripting::detail {
        // Publishes game.GraphicsService (also game.Graphics). The service must outlive the VM.
        void installGraphicsService(lua_State *state, GraphicsService &service);
    }
}

#endif // YORK_ENGINE_SCRIPTING_GRAPHICS_BRIDGE_HXX
