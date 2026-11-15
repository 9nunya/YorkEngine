#ifndef YORK_ENGINE_SCRIPTING_VALUE_BRIDGE_HXX
#define YORK_ENGINE_SCRIPTING_VALUE_BRIDGE_HXX

#include "engine/math/pframe.hxx"

struct lua_State;

namespace york::engine::scripting::detail {
    // Values are immutable userdata; no native Instance is owned by a value.
    void installValues(lua_State *state);
    PFrame checkPFrame(lua_State *state, int index);
    glm::quat checkQuaternion(lua_State *state, int index);
    void pushPFrame(lua_State *state, PFrame frame);
    glm::vec3 checkColor(lua_State *state, int index);
    void pushColor(lua_State *state, glm::vec3 color);
}

#endif // YORK_ENGINE_SCRIPTING_VALUE_BRIDGE_HXX
