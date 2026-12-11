#include "engine/scripting/detail/enum_bridge.hxx"

#include <string>
#include <string_view>

#include "lua.h"
#include "lualib.h"

namespace york::engine::scripting::detail {
    namespace {
        struct NamedValue {
            const char *name;
            int value;
        };

        constexpr NamedValue actionStates[] = {
            { "Pressed", static_cast<int>(InputActionState::Pressed) },
            { "Released", static_cast<int>(InputActionState::Released) },
            { "Tapped", static_cast<int>(InputActionState::Tapped) },
            { "DirectionChanged", static_cast<int>(InputActionState::DirectionChanged) },
        };

        constexpr NamedValue gamepadAxes[] = {
            { "LeftX", static_cast<int>(input::GamepadAxis::LeftX) },
            { "LeftY", static_cast<int>(input::GamepadAxis::LeftY) },
            { "RightX", static_cast<int>(input::GamepadAxis::RightX) },
            { "RightY", static_cast<int>(input::GamepadAxis::RightY) },
            { "LeftTrigger", static_cast<int>(input::GamepadAxis::LeftTrigger) },
            { "RightTrigger", static_cast<int>(input::GamepadAxis::RightTrigger) },
        };

        constexpr NamedValue mouseBehaviors[] = {
            { "Default", static_cast<int>(input::MouseBehavior::Default) },
            { "LockCenter", static_cast<int>(input::MouseBehavior::LockCenter) },
            { "LockCurrentPosition", static_cast<int>(input::MouseBehavior::LockCurrentPosition) },
        };

        constexpr NamedValue animationPriorities[] = {
            { "Core", static_cast<int>(AnimationPriority::Core) },
            { "Idle", static_cast<int>(AnimationPriority::Idle) },
            { "Movement", static_cast<int>(AnimationPriority::Movement) },
            { "Action", static_cast<int>(AnimationPriority::Action) },
            { "Action2", static_cast<int>(AnimationPriority::Action2) },
            { "Action3", static_cast<int>(AnimationPriority::Action3) },
            { "Action4", static_cast<int>(AnimationPriority::Action4) },
        };

        void pushEnumItem(lua_State *state, const char *name, const int value) {
            lua_createtable(state, 0, 2);
            lua_pushstring(state, name);
            lua_setfield(state, -2, "Name");
            lua_pushinteger(state, value);
            lua_setfield(state, -2, "Value");
            lua_setreadonly(state, -1, true);
        }

        void pushEnumItem(lua_State *state, const char *enumType, const char *name) {
            lua_getglobal(state, "Enum");
            lua_getfield(state, -1, enumType);
            lua_getfield(state, -1, name);
            lua_remove(state, -2);
            lua_remove(state, -2);
        }

        bool matchesPublishedItem(lua_State *state, const int index, const std::string_view enumType,
                                  const std::string_view name) {
            if (!lua_istable(state, index))
                return false;
            lua_getglobal(state, "Enum");
            lua_getfield(state, -1, std::string{enumType}.c_str());
            lua_getfield(state, -1, std::string{name}.c_str());
            const bool matches = lua_rawequal(state, -1, index) != 0;
            lua_pop(state, 3);
            return matches;
        }

        // Returns false for ordinary tables, which lets binding parsing tell an
        // Enum item apart from a binding descriptor without raising.
        [[nodiscard]] bool optionalItemName(lua_State *state, const int index,
                                            std::string_view &result) {
            if (!lua_istable(state, index))
                return false;
            lua_getfield(state, index, "Name");
            const char *name = lua_tostring(state, -1);
            lua_pop(state, 1);
            if (name == nullptr)
                return false;
            result = name;
            return true;
        }

        [[nodiscard]] std::string_view itemName(lua_State *state, const int index) {
            std::string_view result;
            if (!optionalItemName(state, index, result))
                luaL_error(state, "expected an Enum item");
            return result;
        }
    }

    void installEnums(lua_State *state) {
        lua_newtable(state);

        lua_newtable(state);
        for (const input::KeyCodeInfo &info : input::keyCodeInfos()) {
            pushEnumItem(state, info.name, static_cast<int>(info.code));
            lua_setfield(state, -2, info.name);
        }
        lua_setreadonly(state, -1, true);
        lua_setfield(state, -2, "KeyCode");

        lua_newtable(state);
        for (const NamedValue &value : actionStates) {
            pushEnumItem(state, value.name, value.value);
            lua_setfield(state, -2, value.name);
        }
        lua_setreadonly(state, -1, true);
        lua_setfield(state, -2, "InputActionState");

        lua_newtable(state);
        for (const NamedValue &value : gamepadAxes) {
            pushEnumItem(state, value.name, value.value);
            lua_setfield(state, -2, value.name);
        }
        lua_setreadonly(state, -1, true);
        lua_setfield(state, -2, "GamepadAxis");

        lua_newtable(state);
        for (const NamedValue &value : mouseBehaviors) {
            pushEnumItem(state, value.name, value.value);
            lua_setfield(state, -2, value.name);
        }
        lua_setreadonly(state, -1, true);
        lua_setfield(state, -2, "MouseBehavior");

        lua_newtable(state);
        for (const NamedValue &value : animationPriorities) {
            pushEnumItem(state, value.name, value.value);
            lua_setfield(state, -2, value.name);
        }
        lua_setreadonly(state, -1, true);
        lua_setfield(state, -2, "AnimationPriority");

        // One row in shellUiInfos() is one enum item: adding a built-in interface needs no change here.
        lua_newtable(state);
        for (const ShellUiInfo &info : shellUiInfos()) {
            const std::string name{info.name};
            pushEnumItem(state, name.c_str(), static_cast<int>(info.id));
            lua_setfield(state, -2, name.c_str());
        }
        lua_setreadonly(state, -1, true);
        lua_setfield(state, -2, "ShellUi");

        lua_setreadonly(state, -1, true);
        lua_setglobal(state, "Enum");
    }

    void pushAnimationPriority(lua_State *state, const AnimationPriority value) {
        for (const NamedValue &entry : animationPriorities) {
            if (static_cast<int>(value) == entry.value) {
                pushEnumItem(state, "AnimationPriority", entry.name);
                return;
            }
        }
        luaL_error(state, "unknown AnimationPriority");
    }

    AnimationPriority checkAnimationPriority(lua_State *state, const int index) {
        if (!lua_istable(state, index))
            luaL_error(state, "expected Enum.AnimationPriority");
        const std::string_view name = itemName(state, index);
        for (const NamedValue &entry : animationPriorities) {
            if (name != entry.name)
                continue;
            if (!matchesPublishedItem(state, index, "AnimationPriority", name)) {
                luaL_error(state, "expected an Enum.AnimationPriority value");
                return AnimationPriority::Core;
            }
            return static_cast<AnimationPriority>(entry.value);
        }
        luaL_error(state, "unknown AnimationPriority: %s", std::string{name}.c_str());
        return AnimationPriority::Core;
    }

    void pushShellUi(lua_State *state, const ShellUi value) {
        for (const ShellUiInfo &info : shellUiInfos()) {
            if (info.id == value) {
                const std::string name{info.name};
                pushEnumItem(state, "ShellUi", name.c_str());
                return;
            }
        }
        luaL_error(state, "unknown ShellUi");
    }

    ShellUi checkShellUi(lua_State *state, const int index) {
        if (!lua_istable(state, index))
            luaL_error(state, "expected an Enum.ShellUi item");
        const std::string_view name = itemName(state, index);
        if (const ShellUiInfo *info = findShellUi(name)) {
            if (!matchesPublishedItem(state, index, "ShellUi", name))
                luaL_error(state, "expected an Enum.ShellUi item");
            return info->id;
        }
        luaL_error(state, "unknown ShellUi: %s", std::string{name}.c_str());
        return ShellUi::DebugPanel;
    }

    void pushKeyCode(lua_State *state, const input::KeyCode code) {
        pushEnumItem(state, "KeyCode", input::keyCodeName(code));
    }

    void pushInputActionState(lua_State *state, const InputActionState value) {
        for (const NamedValue &entry : actionStates) {
            if (static_cast<int>(value) == entry.value) {
                pushEnumItem(state, "InputActionState", entry.name);
                return;
            }
        }
        luaL_error(state, "unknown InputActionState");
    }

    void pushGamepadAxis(lua_State *state, const input::GamepadAxis value) {
        for (const NamedValue &entry : gamepadAxes) {
            if (static_cast<int>(value) == entry.value) {
                pushEnumItem(state, "GamepadAxis", entry.name);
                return;
            }
        }
        luaL_error(state, "unknown GamepadAxis");
    }

    void pushMouseBehavior(lua_State *state, const input::MouseBehavior value) {
        for (const NamedValue &entry : mouseBehaviors) {
            if (static_cast<int>(value) == entry.value) {
                pushEnumItem(state, "MouseBehavior", entry.name);
                return;
            }
        }
        luaL_error(state, "unknown MouseBehavior");
    }

    bool isKeyCode(lua_State *state, const int index) {
        std::string_view name;
        if (!optionalItemName(state, index, name))
            return false;
        return input::keyCodeFromName(name).has_value() &&
               matchesPublishedItem(state, index, "KeyCode", name);
    }

    input::KeyCode checkKeyCode(lua_State *state, const int index) {
        if (!lua_istable(state, index))
            luaL_error(state, "expected Enum.KeyCode");
        const std::string_view name = itemName(state, index);
        const auto code = input::keyCodeFromName(name);
        if (!code) {
            luaL_error(state, "unknown KeyCode: %s", std::string{name}.c_str());
            return input::KeyCode::Unknown;
        }
        if (!matchesPublishedItem(state, index, "KeyCode", name)) {
            luaL_error(state, "expected an Enum.KeyCode value");
            return input::KeyCode::Unknown;
        }
        return *code;
    }

    input::GamepadAxis checkGamepadAxis(lua_State *state, const int index) {
        if (!lua_istable(state, index))
            luaL_error(state, "expected Enum.GamepadAxis");
        const std::string_view name = itemName(state, index);
        for (const NamedValue &entry : gamepadAxes) {
            if (name != entry.name)
                continue;
            if (!matchesPublishedItem(state, index, "GamepadAxis", name)) {
                luaL_error(state, "expected an Enum.GamepadAxis value");
                return input::GamepadAxis::LeftX;
            }
            return static_cast<input::GamepadAxis>(entry.value);
        }
        luaL_error(state, "unknown GamepadAxis: %s", std::string{name}.c_str());
        return input::GamepadAxis::LeftX;
    }

    input::MouseBehavior checkMouseBehavior(lua_State *state, const int index) {
        if (!lua_istable(state, index))
            luaL_error(state, "expected Enum.MouseBehavior");
        const std::string_view name = itemName(state, index);
        for (const NamedValue &entry : mouseBehaviors) {
            if (name != entry.name)
                continue;
            if (!matchesPublishedItem(state, index, "MouseBehavior", name)) {
                luaL_error(state, "expected an Enum.MouseBehavior value");
                return input::MouseBehavior::Default;
            }
            return static_cast<input::MouseBehavior>(entry.value);
        }
        luaL_error(state, "unknown MouseBehavior: %s", std::string{name}.c_str());
        return input::MouseBehavior::Default;
    }
}
