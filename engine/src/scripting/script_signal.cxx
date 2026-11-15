#include "engine/scripting/detail/script_signal.hxx"

#include <new>
#include <string_view>
#include <utility>

#include "lua.h"
#include "lualib.h"

namespace york::engine::scripting::detail {
    namespace {
        constexpr const char *signalMeta = "York.RunSignal";
        constexpr const char *connectionMeta = "York.Connection";

        struct SignalUserdata {
            std::shared_ptr<Signal> signal;
        };

        struct Connection {
            std::shared_ptr<Slot> slot;
        };

        Signal &checkSignal(lua_State *state) {
            return *static_cast<SignalUserdata *>(luaL_checkudata(state, 1, signalMeta))->signal;
        }

        Connection &checkConnection(lua_State *state) {
            return *static_cast<Connection *>(luaL_checkudata(state, 1, connectionMeta));
        }

        int disconnect(lua_State *state) {
            checkConnection(state).slot->disconnect();
            return 0;
        }

        int connectionIndex(lua_State *state) {
            const auto &connection = checkConnection(state);
            const std::string_view name{luaL_checkstring(state, 2)};
            if (name == "Connected") lua_pushboolean(state, connection.slot->reference != LUA_NOREF);
            else if (name == "Disconnect") lua_pushcfunction(state, disconnect, "Disconnect");
            else luaL_error(state, "unknown Connection property");
            return 1;
        }

        int connect(lua_State *state) {
            Signal &signal = checkSignal(state);
            if (!signal.alive) luaL_error(state, "signal owner has been destroyed");
            luaL_checktype(state, 2, LUA_TFUNCTION);
            // Allocate the userdata first so its destructor is valid even if
            // registering the callback or extending the slot list fails.
            auto *storage = lua_newuserdatadtor(state, sizeof(Connection), [](lua_State *, void *value) {
                static_cast<Connection *>(value)->~Connection();
            });
            auto *connection = new (storage) Connection{std::make_shared<Slot>()};
            connection->slot->state = signal.state;
            luaL_getmetatable(state, connectionMeta);
            lua_setmetatable(state, -2);
            signal.slots.push_back(connection->slot);
            connection->slot->reference = lua_ref(state, 2);
            return 1;
        }

        int signalIndex(lua_State *state) {
            checkSignal(state);
            const std::string_view name{luaL_checkstring(state, 2)};
            if (name != "Connect") luaL_error(state, "unknown signal property");
            lua_pushcfunction(state, connect, "Connect");
            return 1;
        }

        void installMetatable(lua_State *state, const char *name, lua_CFunction index) {
            // Re-publishing a service must not reconfigure an existing locked
            // metatable; every bridge shares the same signal implementation.
            if (luaL_newmetatable(state, name) == 0) {
                lua_pop(state, 1);
                return;
            }
            lua_pushcfunction(state, index, nullptr);
            lua_setfield(state, -2, "__index");
            lua_pushstring(state, "locked");
            lua_setfield(state, -2, "__metatable");
            lua_setreadonly(state, -1, true);
            lua_pop(state, 1);
        }
    }

    void Slot::disconnect() {
        if (reference == LUA_NOREF) return;
        lua_unref(state, reference);
        reference = LUA_NOREF;
    }

    void installSignalMetatables(lua_State *state) {
        installMetatable(state, signalMeta, signalIndex);
        installMetatable(state, connectionMeta, connectionIndex);
    }

    void pushSignal(lua_State *state, const std::shared_ptr<Signal> &signal) {
        auto *storage = lua_newuserdatadtor(state, sizeof(SignalUserdata), [](lua_State *, void *value) {
            static_cast<SignalUserdata *>(value)->~SignalUserdata();
        });
        new (storage) SignalUserdata{signal};
        luaL_getmetatable(state, signalMeta);
        lua_setmetatable(state, -2);
    }

    void invalidateSignal(Signal &signal) {
        signal.alive = false;
        for (const auto &slot : signal.slots) slot->disconnect();
        signal.slots.clear();
    }

    void dispatchSignal(Signal &signal, const InvokeCallback &invoke,
                        const PushArguments &arguments, std::vector<std::string> &diagnostics) {
        // Snapshot preserves connection order and delays newly added callbacks
        // until the next event; a disconnection takes effect immediately.
        const auto snapshot = signal.slots;
        for (const auto &slot : snapshot) {
            if (slot->reference == LUA_NOREF) continue;
            std::string error = invoke(slot->reference, arguments);
            if (!error.empty()) {
                diagnostics.push_back(std::move(error));
                slot->disconnect();
            }
        }
        std::erase_if(signal.slots, [](const auto &slot) { return slot->reference == LUA_NOREF; });
    }
}
