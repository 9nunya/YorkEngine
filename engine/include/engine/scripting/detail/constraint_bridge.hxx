#ifndef YORK_ENGINE_SCRIPTING_CONSTRAINT_BRIDGE_HXX
#define YORK_ENGINE_SCRIPTING_CONSTRAINT_BRIDGE_HXX

#include <string_view>

struct lua_State;

namespace york::engine {
    class Instance;

    namespace scripting::detail {
        // Shared validation rejects foreign userdata and handles invalidated by
        // native or scripted destruction before any method touches the object.
        Instance &checkInstance(lua_State *state, int index);

        // Pushes a method only when it is supported by this constraint type.
        // Returns false without changing the stack for an unknown method.
        bool pushConstraintMethod(lua_State *state, Instance &instance, std::string_view name);
    }
}

#endif // YORK_ENGINE_SCRIPTING_CONSTRAINT_BRIDGE_HXX
