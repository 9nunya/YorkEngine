#ifndef YORK_ENGINE_SCRIPTING_ENUM_BRIDGE_HXX
#define YORK_ENGINE_SCRIPTING_ENUM_BRIDGE_HXX

#include "engine/animation/animation_track.hxx"
#include "engine/input/input_service.hxx"
#include "engine/input/key_code.hxx"
#include "engine/ui/shell_service.hxx"
#include "input/gamepad_input.hxx"

struct lua_State;

namespace york::engine::scripting::detail {
    // Publishes the immutable Enum table used by every input-facing API.
    void installEnums(lua_State *state);

    void pushKeyCode(lua_State *state, input::KeyCode code);
    void pushInputActionState(lua_State *state, InputActionState value);
    void pushGamepadAxis(lua_State *state, input::GamepadAxis axis);
    void pushMouseBehavior(lua_State *state, input::MouseBehavior behavior);
    void pushAnimationPriority(lua_State *state, AnimationPriority priority);
    [[nodiscard]] AnimationPriority checkAnimationPriority(lua_State *state, int index);
    // Enum.ShellUi: the engine's own interfaces (F9 panel, notices).
    void pushShellUi(lua_State *state, ShellUi value);
    [[nodiscard]] ShellUi checkShellUi(lua_State *state, int index);

    // These reject strings and arbitrary tables: only the published enum items
    // are accepted, so a typo fails immediately instead of binding nothing.
    [[nodiscard]] input::KeyCode checkKeyCode(lua_State *state, int index);
    [[nodiscard]] input::GamepadAxis checkGamepadAxis(lua_State *state, int index);
    [[nodiscard]] input::MouseBehavior checkMouseBehavior(lua_State *state, int index);
    [[nodiscard]] bool isKeyCode(lua_State *state, int index);
}

#endif // YORK_ENGINE_SCRIPTING_ENUM_BRIDGE_HXX
