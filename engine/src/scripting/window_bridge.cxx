#include "engine/scripting/detail/window_bridge.hxx"

#include <cmath>
#include <limits>
#include <string>
#include <utility>

#include "engine/window/window_service.hxx"
#include "lua.h"
#include "lualib.h"

namespace york::engine::scripting::detail {
    namespace {
        WindowService &serviceFrom(lua_State *state) {
            return *static_cast<WindowService *>(lua_touserdata(state, lua_upvalueindex(1)));
        }

        int checkInt(lua_State *state, const int index) {
            const double value = luaL_checknumber(state, index);
            if (!std::isfinite(value) ||
                value < static_cast<double>(std::numeric_limits<int>::min()) ||
                value > static_cast<double>(std::numeric_limits<int>::max()))
                luaL_error(state, "window coordinate must be a finite integer");
            return static_cast<int>(value);
        }

        void pushPair(lua_State *state, const std::pair<int, int> value) {
            lua_pushvector(state, static_cast<float>(value.first),
                           static_cast<float>(value.second), 0.0f);
        }

        int setPosition(lua_State *state) {
            serviceFrom(state).setPosition(checkInt(state, 2), checkInt(state, 3));
            return 0;
        }

        int getPosition(lua_State *state) {
            pushPair(state, serviceFrom(state).position());
            return 1;
        }

        int setSize(lua_State *state) {
            serviceFrom(state).setSize(checkInt(state, 2), checkInt(state, 3));
            return 0;
        }

        int getSize(lua_State *state) {
            pushPair(state, serviceFrom(state).size());
            return 1;
        }

        int getFramebufferSize(lua_State *state) {
            pushPair(state, serviceFrom(state).framebufferSize());
            return 1;
        }

        int setFullscreen(lua_State *state) {
            serviceFrom(state).setFullscreen(luaL_checkboolean(state, 2));
            return 0;
        }

        int isFullscreen(lua_State *state) {
            lua_pushboolean(state, serviceFrom(state).isFullscreen() ? 1 : 0);
            return 1;
        }

        int setBorderless(lua_State *state) {
            serviceFrom(state).setBorderless(luaL_checkboolean(state, 2));
            return 0;
        }

        int isBorderless(lua_State *state) {
            lua_pushboolean(state, serviceFrom(state).isBorderless() ? 1 : 0);
            return 1;
        }

        int setResizable(lua_State *state) {
            serviceFrom(state).setResizable(luaL_checkboolean(state, 2));
            return 0;
        }

        int isResizable(lua_State *state) {
            lua_pushboolean(state, serviceFrom(state).isResizable() ? 1 : 0);
            return 1;
        }

        int setTitle(lua_State *state) {
            serviceFrom(state).setTitle(luaL_checkstring(state, 2));
            return 0;
        }

        int minimize(lua_State *state) { serviceFrom(state).minimize(); return 0; }
        int maximize(lua_State *state) { serviceFrom(state).maximize(); return 0; }
        int restore(lua_State *state) { serviceFrom(state).restore(); return 0; }
        int focus(lua_State *state) { serviceFrom(state).focus(); return 0; }
        int requestAttention(lua_State *state) { serviceFrom(state).requestAttention(); return 0; }

        int close(lua_State *state) {
            serviceFrom(state).setShouldClose(true);
            return 0;
        }

        void setMethod(lua_State *state, WindowService *service, const char *name,
                       lua_CFunction function) {
            lua_pushlightuserdata(state, service);
            lua_pushcclosure(state, function, name, 1);
            lua_setfield(state, -2, name);
        }
    }

    void installWindowService(lua_State *state, WindowService &service) {
        lua_getglobal(state, "game");
        if (!lua_istable(state, -1)) {
            lua_pop(state, 1);
            return;
        }
        lua_newtable(state);
        setMethod(state, &service, "SetPosition", setPosition);
        setMethod(state, &service, "GetPosition", getPosition);
        setMethod(state, &service, "SetSize", setSize);
        setMethod(state, &service, "GetSize", getSize);
        setMethod(state, &service, "GetFramebufferSize", getFramebufferSize);
        setMethod(state, &service, "SetFullscreen", setFullscreen);
        setMethod(state, &service, "IsFullscreen", isFullscreen);
        setMethod(state, &service, "SetBorderless", setBorderless);
        setMethod(state, &service, "IsBorderless", isBorderless);
        setMethod(state, &service, "SetResizable", setResizable);
        setMethod(state, &service, "IsResizable", isResizable);
        setMethod(state, &service, "SetTitle", setTitle);
        setMethod(state, &service, "Minimize", minimize);
        setMethod(state, &service, "Maximize", maximize);
        setMethod(state, &service, "Restore", restore);
        setMethod(state, &service, "Focus", focus);
        setMethod(state, &service, "RequestAttention", requestAttention);
        setMethod(state, &service, "Close", close);
        lua_setreadonly(state, -1, true);
        lua_setfield(state, -2, "WindowService");
        lua_pop(state, 1);
    }
}
