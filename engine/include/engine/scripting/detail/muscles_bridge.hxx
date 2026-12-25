#ifndef YORK_ENGINE_SCRIPTING_MUSCLES_BRIDGE_HXX
#define YORK_ENGINE_SCRIPTING_MUSCLES_BRIDGE_HXX

struct lua_State;

namespace york::engine {
    namespace physics { class Simulation; }

    namespace scripting::detail {
        // The Muscles type, once per Luau state.
        void installMuscles(lua_State *state);
        // World:AddMuscles(rig): argument 2 describes the figure; pushes its Muscles.
        int addMuscles(lua_State *state, physics::Simulation &simulation);
    }
}

#endif // YORK_ENGINE_SCRIPTING_MUSCLES_BRIDGE_HXX
