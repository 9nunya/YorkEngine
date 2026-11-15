#include "engine/scripting/detail/input_bridge.hxx"

#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "engine/input/input_service.hxx"
#include "engine/scripting/detail/enum_bridge.hxx"
#include "lua.h"
#include "lualib.h"

namespace york::engine {
    namespace {
        using scripting::detail::Signal;

        // Methods are normally called as `service:Method(...)`. Accepting the
        // unbound form keeps diagnostics and helper callbacks usable.
        int argumentOffset(lua_State *state) {
            return lua_istable(state, 1) ? 1 : 0;
        }

        std::string_view checkString(lua_State *state, const int index) {
            return luaL_checkstring(state, index);
        }

        void pushVector(lua_State *state, const glm::vec2 value) {
            lua_pushvector(state, value.x, value.y, 0.0f);
        }

        void parseKeyArray(lua_State *state, const int index, std::vector<input::KeyCode> &keys) {
            const int normalized = lua_absindex(state, index);
            const int length = static_cast<int>(lua_objlen(state, normalized));
            for (int i = 1; i <= length; ++i) {
                lua_rawgeti(state, normalized, i);
                keys.push_back(scripting::detail::checkKeyCode(state, -1));
                lua_pop(state, 1);
            }
        }

        InputActionBinding parseBinding(lua_State *state, const int index) {
            InputActionBinding binding;
            if (!lua_istable(state, index)) {
                binding.keys.push_back(scripting::detail::checkKeyCode(state, index));
                return binding;
            }
            if (scripting::detail::isKeyCode(state, index)) {
                binding.keys.push_back(scripting::detail::checkKeyCode(state, index));
                return binding;
            }

            const int normalized = lua_absindex(state, index);
            const int arrayLength = static_cast<int>(lua_objlen(state, normalized));
            if (arrayLength > 0) {
                parseKeyArray(state, normalized, binding.keys);
                return binding;
            }

            lua_getfield(state, normalized, "Direction");
            if (!lua_isnil(state, -1)) {
                if (!lua_istable(state, -1)) {
                    lua_pop(state, 1);
                    luaL_error(state, "Direction must be a table of enum keys");
                }
                const int direction = lua_absindex(state, -1);
                const auto field = [state, direction](const char *primary, const char *alias) {
                    lua_getfield(state, direction, primary);
                    if (lua_isnil(state, -1) && alias != nullptr) {
                        lua_pop(state, 1);
                        lua_getfield(state, direction, alias);
                    }
                    if (lua_isnil(state, -1)) {
                        lua_pop(state, 1);
                        luaL_error(state, "Direction is missing %s", primary);
                    }
                    const input::KeyCode key = scripting::detail::checkKeyCode(state, -1);
                    lua_pop(state, 1);
                    return key;
                };
                InputActionBinding::Directional value;
                value.up = field("Up", "Forward");
                value.down = field("Down", "Backward");
                value.left = field("Left", nullptr);
                value.right = field("Right", nullptr);
                lua_pop(state, 1);
                binding.directional = value;
                return binding;
            }
            lua_pop(state, 1);

            lua_getfield(state, normalized, "Keys");
            if (!lua_isnil(state, -1)) {
                if (!lua_istable(state, -1)) {
                    lua_pop(state, 1);
                    luaL_error(state, "Keys must be an array of enum keys");
                }
                parseKeyArray(state, -1, binding.keys);
                lua_pop(state, 1);
            } else {
                lua_pop(state, 1);
            }
            if (!binding.keys.empty())
                return binding;

            lua_getfield(state, normalized, "Key");
            if (!lua_isnil(state, -1)) {
                binding.keys.push_back(scripting::detail::checkKeyCode(state, -1));
                lua_pop(state, 1);
                return binding;
            }
            lua_pop(state, 1);
            luaL_error(state, "action binding requires Key, Keys, an array, or Direction");
            return binding;
        }
    }

    class InputServiceBridge::Impl {
    public:
        Impl(lua_State *state, InputService &service, Invoke invoke)
            : state{state}, service{service}, invoke{std::move(invoke)},
              actionChangedSignal{std::make_shared<Signal>(state)} {
            actionConnection = service.ActionChanged.connect(
                [this](const InputActionChange &change) { dispatchAction(change); });
            keyConnection = service.KeyPressed.connect(
                [this](const input::KeyCode key) { dispatchKey(key); });
        }

        ~Impl() {
            actionConnection.disconnect();
            keyConnection.disconnect();
            scripting::detail::invalidateSignal(*actionChangedSignal);
            for (auto &[name, signal] : actionSignals) {
                (void)name;
                scripting::detail::invalidateSignal(*signal);
            }
            for (auto &[code, signal] : keySignals) {
                (void)code;
                scripting::detail::invalidateSignal(*signal);
            }
        }

        void dispatchAction(const InputActionChange &change) {
            scripting::detail::PushArguments arguments = [change](lua_State *thread) {
                lua_pushlstring(thread, change.action.data(), change.action.size());
                scripting::detail::pushInputActionState(thread, change.state);
                lua_pushvector(thread, change.direction.x, change.direction.y, 0.0f);
                return 3;
            };
            scripting::detail::dispatchSignal(*actionChangedSignal, invoke, arguments, diagnostics);
            if (change.state != InputActionState::Pressed)
                return;
            const auto found = actionSignals.find(change.action);
            if (found == actionSignals.end())
                return;
            scripting::detail::PushArguments pressed = [change](lua_State *thread) {
                lua_pushlstring(thread, change.action.data(), change.action.size());
                scripting::detail::pushInputActionState(thread, change.state);
                return 2;
            };
            scripting::detail::dispatchSignal(*found->second, invoke, pressed, diagnostics);
        }

        void dispatchKey(const input::KeyCode key) {
            const auto found = keySignals.find(static_cast<int>(key));
            if (found == keySignals.end())
                return;
            const char *name = input::keyCodeName(key);
            scripting::detail::PushArguments arguments = [name](lua_State *thread) {
                lua_pushstring(thread, name);
                return 1;
            };
            scripting::detail::dispatchSignal(*found->second, invoke, arguments, diagnostics);
        }

        std::shared_ptr<Signal> actionPressSignal(const std::string &name) {
            const auto found = actionSignals.find(name);
            if (found != actionSignals.end())
                return found->second;
            auto signal = std::make_shared<Signal>(state);
            actionSignals.emplace(name, signal);
            return signal;
        }

        std::shared_ptr<Signal> keyPressSignal(const input::KeyCode key) {
            const auto found = keySignals.find(static_cast<int>(key));
            if (found != keySignals.end())
                return found->second;
            auto signal = std::make_shared<Signal>(state);
            keySignals.emplace(static_cast<int>(key), signal);
            return signal;
        }

        static Impl &from(lua_State *state) {
            return *static_cast<Impl *>(lua_touserdata(state, lua_upvalueindex(1)));
        }

        static int registerAction(lua_State *state) {
            Impl &bridge = from(state);
            const int offset = argumentOffset(state);
            const std::string_view name = checkString(state, 1 + offset);
            InputActionBinding binding = parseBinding(state, 2 + offset);
            try {
                bridge.service.registerAction(std::string{name}, std::move(binding));
            } catch (const std::invalid_argument &error) {
                luaL_error(state, "%s", error.what());
            }
            lua_pushboolean(state, 1);
            return 1;
        }

        static int unregisterAction(lua_State *state) {
            Impl &bridge = from(state);
            const int offset = argumentOffset(state);
            const std::string_view name = checkString(state, 1 + offset);
            const bool removed = bridge.service.unregisterAction(name);
            if (removed) {
                const auto found = bridge.actionSignals.find(std::string{name});
                if (found != bridge.actionSignals.end()) {
                    scripting::detail::invalidateSignal(*found->second);
                    bridge.actionSignals.erase(found);
                }
            }
            lua_pushboolean(state, removed ? 1 : 0);
            return 1;
        }

        static int hasAction(lua_State *state) {
            Impl &bridge = from(state);
            lua_pushboolean(state, bridge.service.hasAction(checkString(state, 1 + argumentOffset(state))) ? 1 : 0);
            return 1;
        }

        static int setActionEnabled(lua_State *state) {
            Impl &bridge = from(state);
            const int offset = argumentOffset(state);
            const std::string_view name = checkString(state, 1 + offset);
            const bool enabled = luaL_checkboolean(state, 2 + offset);
            lua_pushboolean(state, bridge.service.setActionEnabled(name, enabled) ? 1 : 0);
            return 1;
        }

        static int isActionEnabled(lua_State *state) {
            Impl &bridge = from(state);
            lua_pushboolean(state, bridge.service.isActionEnabled(checkString(state, 1 + argumentOffset(state))) ? 1 : 0);
            return 1;
        }

        static int isActionDown(lua_State *state) {
            Impl &bridge = from(state);
            lua_pushboolean(state, bridge.service.isActionDown(checkString(state, 1 + argumentOffset(state))) ? 1 : 0);
            return 1;
        }

        static int wasActionPressed(lua_State *state) {
            Impl &bridge = from(state);
            lua_pushboolean(state, bridge.service.wasActionPressed(checkString(state, 1 + argumentOffset(state))) ? 1 : 0);
            return 1;
        }

        static int getActionDirection(lua_State *state) {
            Impl &bridge = from(state);
            pushVector(state, bridge.service.actionDirection(checkString(state, 1 + argumentOffset(state))));
            return 1;
        }

        static int isKeyDown(lua_State *state) {
            Impl &bridge = from(state);
            const input::KeyCode key = scripting::detail::checkKeyCode(state, 1 + argumentOffset(state));
            lua_pushboolean(state, bridge.service.isKeyDown(key) ? 1 : 0);
            return 1;
        }

        static int wasKeyPressed(lua_State *state) {
            Impl &bridge = from(state);
            const input::KeyCode key = scripting::detail::checkKeyCode(state, 1 + argumentOffset(state));
            lua_pushboolean(state, bridge.service.wasKeyPressed(key) ? 1 : 0);
            return 1;
        }

        static int getGamepadAxis(lua_State *state) {
            Impl &bridge = from(state);
            const input::GamepadAxis axis = scripting::detail::checkGamepadAxis(state, 1 + argumentOffset(state));
            lua_pushnumber(state, bridge.service.gamepadAxis(axis));
            return 1;
        }

        static int onActionPress(lua_State *state) {
            Impl &bridge = from(state);
            const std::string_view name = checkString(state, 1 + argumentOffset(state));
            scripting::detail::pushSignal(state, bridge.actionPressSignal(std::string{name}));
            return 1;
        }

        static int onKeyPress(lua_State *state) {
            Impl &bridge = from(state);
            const input::KeyCode key = scripting::detail::checkKeyCode(state, 1 + argumentOffset(state));
            scripting::detail::pushSignal(state, bridge.keyPressSignal(key));
            return 1;
        }

        static int getMouseDelta(lua_State *state) {
            Impl &bridge = from(state);
            pushVector(state, bridge.service.consumeMouseDelta());
            return 1;
        }

        static int getScrollDelta(lua_State *state) {
            Impl &bridge = from(state);
            pushVector(state, bridge.service.consumeScrollDelta());
            return 1;
        }

        static int getMousePosition(lua_State *state) {
            Impl &bridge = from(state);
            pushVector(state, bridge.service.mousePosition());
            return 1;
        }

        static int isMouseCaptured(lua_State *state) {
            Impl &bridge = from(state);
            lua_pushboolean(state, bridge.service.isMouseCaptured() ? 1 : 0);
            return 1;
        }

        static int setMouseCaptured(lua_State *state) {
            Impl &bridge = from(state);
            bridge.service.setMouseCaptured(luaL_checkboolean(state, 1 + argumentOffset(state)));
            return 0;
        }

        static int getMouseBehavior(lua_State *state) {
            Impl &bridge = from(state);
            scripting::detail::pushMouseBehavior(state, bridge.service.mouseBehavior());
            return 1;
        }

        static int setMouseBehavior(lua_State *state) {
            Impl &bridge = from(state);
            bridge.service.setMouseBehavior(
                scripting::detail::checkMouseBehavior(state, 1 + argumentOffset(state)));
            return 0;
        }

        void install() {
            scripting::detail::installSignalMetatables(state);
            lua_getglobal(state, "game");
            if (!lua_istable(state, -1)) {
                lua_pop(state, 1);
                return;
            }
            lua_newtable(state);
            setMethod(state, "RegisterAction", registerAction);
            setMethod(state, "UnregisterAction", unregisterAction);
            setMethod(state, "HasAction", hasAction);
            setMethod(state, "SetActionEnabled", setActionEnabled);
            setMethod(state, "IsActionEnabled", isActionEnabled);
            setMethod(state, "IsActionDown", isActionDown);
            setMethod(state, "WasActionPressed", wasActionPressed);
            setMethod(state, "GetActionDirection", getActionDirection);
            setMethod(state, "IsKeyDown", isKeyDown);
            setMethod(state, "WasKeyPressed", wasKeyPressed);
            setMethod(state, "GetGamepadAxis", getGamepadAxis);
            setMethod(state, "OnActionPress", onActionPress);
            setMethod(state, "OnKeyPress", onKeyPress);
            setMethod(state, "GetMouseDelta", getMouseDelta);
            setMethod(state, "GetScrollDelta", getScrollDelta);
            setMethod(state, "GetMousePosition", getMousePosition);
            setMethod(state, "IsMouseCaptured", isMouseCaptured);
            setMethod(state, "SetMouseCaptured", setMouseCaptured);
            setMethod(state, "GetMouseBehavior", getMouseBehavior);
            setMethod(state, "SetMouseBehavior", setMouseBehavior);
            scripting::detail::pushSignal(state, actionChangedSignal);
            lua_setfield(state, -2, "ActionChanged");
            lua_setreadonly(state, -1, true);
            lua_setfield(state, -2, "InputService");
            lua_pop(state, 1);
        }

        void setMethod(lua_State *state, const char *name, lua_CFunction function) {
            lua_pushlightuserdata(state, this);
            lua_pushcclosure(state, function, name, 1);
            lua_setfield(state, -2, name);
        }

        lua_State *state;
        InputService &service;
        Invoke invoke;
        std::shared_ptr<Signal> actionChangedSignal;
        std::unordered_map<std::string, std::shared_ptr<Signal>> actionSignals;
        std::unordered_map<int, std::shared_ptr<Signal>> keySignals;
        Event<InputActionChange>::Connection actionConnection;
        Event<input::KeyCode>::Connection keyConnection;
        std::vector<std::string> diagnostics;
    };

    InputServiceBridge::InputServiceBridge(lua_State *state, InputService &service, Invoke invoke)
        : impl_{std::make_unique<Impl>(state, service, std::move(invoke))} {}
    InputServiceBridge::~InputServiceBridge() = default;
    void InputServiceBridge::install() { impl_->install(); }
    std::vector<std::string> InputServiceBridge::takeDiagnostics() {
        return std::exchange(impl_->diagnostics, {});
    }
}
