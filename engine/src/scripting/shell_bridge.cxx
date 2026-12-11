#include "engine/scripting/detail/shell_bridge.hxx"

#include <string>

#include "engine/scripting/detail/enum_bridge.hxx"
#include "engine/ui/shell_service.hxx"
#include "lua.h"
#include "lualib.h"

namespace york::engine::scripting::detail {
    namespace {
        ShellService &serviceFrom(lua_State *state) {
            return *static_cast<ShellService *>(lua_touserdata(state, lua_upvalueindex(1)));
        }
        void setMethod(lua_State *state, ShellService *service, const char *name, lua_CFunction function) {
            lua_pushlightuserdata(state, service);
            lua_pushcclosure(state, function, name, 1);
            lua_setfield(state, -2, name);
        }

        // SetEnabled(Enum.ShellUi.X, on) -> true if the interface now matches; false if it is
        // forced on and cannot be switched off.
        int setEnabled(lua_State *state) {
            const ShellUi which = checkShellUi(state, 2);
            luaL_checktype(state, 3, LUA_TBOOLEAN);
            lua_pushboolean(state, serviceFrom(state).setEnabled(which, lua_toboolean(state, 3) != 0));
            return 1;
        }
        int isEnabled(lua_State *state) {
            lua_pushboolean(state, serviceFrom(state).isEnabled(checkShellUi(state, 2)));
            return 1;
        }
        int isForced(lua_State *state) {
            lua_pushboolean(state, serviceFrom(state).isForced(checkShellUi(state, 2)));
            return 1;
        }
        int getAll(lua_State *state) {
            lua_createtable(state, static_cast<int>(shellUiInfos().size()), 0);
            int index = 1;
            for (const ShellUiInfo &info : shellUiInfos()) {
                pushShellUi(state, info.id);
                lua_rawseti(state, -2, index++);
            }
            return 1;
        }
    }

    void installShellService(lua_State *state, ShellService &service) {
        lua_getglobal(state, "game");
        if (!lua_istable(state, -1)) {
            lua_pop(state, 1);
            return;
        }
        lua_newtable(state);
        setMethod(state, &service, "SetEnabled", setEnabled);
        setMethod(state, &service, "IsEnabled", isEnabled);
        setMethod(state, &service, "IsForced", isForced);
        setMethod(state, &service, "GetAll", getAll);
        lua_setreadonly(state, -1, true);
        lua_setfield(state, -2, "ShellService");
        lua_pop(state, 1);
    }
}
