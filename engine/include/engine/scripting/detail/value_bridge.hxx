#ifndef YORK_ENGINE_SCRIPTING_VALUE_BRIDGE_HXX
#define YORK_ENGINE_SCRIPTING_VALUE_BRIDGE_HXX

#include "engine/math/pframe.hxx"

struct lua_State;

namespace york::engine::scripting::detail {
    // Luau userdata tags for the engine's hot types. Each tag carries its
    // metatable (lua_setuserdatametatable), so checking a value's type and
    // pushing a new one are O(1): no registry lookup by name per call.
    enum UserdataTag : int {
        InstanceUserdata = 1,
        QuaternionUserdata = 2,
        PFrameUserdata = 3,
        Color3Userdata = 4,
        MusclesUserdata = 5,
    };

    // Values are immutable userdata; no native Instance is owned by a value.
    void installValues(lua_State *state);
    PFrame checkPFrame(lua_State *state, int index);
    glm::quat checkQuaternion(lua_State *state, int index);
    void pushPFrame(lua_State *state, PFrame frame);
    // A Quaternion value.
    void pushRotation(lua_State *state, glm::quat rotation);
    glm::vec3 checkColor(lua_State *state, int index);
    void pushColor(lua_State *state, glm::vec3 color);
}

#endif // YORK_ENGINE_SCRIPTING_VALUE_BRIDGE_HXX
