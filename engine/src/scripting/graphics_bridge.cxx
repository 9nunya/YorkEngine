#include "engine/scripting/detail/graphics_bridge.hxx"

#include <string>
#include <type_traits>
#include <utility>

#include "engine/render/graphics_service.hxx"
#include "lua.h"
#include "lualib.h"

namespace york::engine::scripting::detail {
    namespace {
        GraphicsService &serviceFrom(lua_State *state) {
            return *static_cast<GraphicsService *>(lua_touserdata(state, lua_upvalueindex(1)));
        }

        // Setters answer true when the value was accepted: a bad value from a
        // settings menu is a normal outcome, not a script error.
        int pushResult(lua_State *state, const bool ok) {
            lua_pushboolean(state, ok ? 1 : 0);
            return 1;
        }

        int getPreset(lua_State *state) {
            const std::string name = serviceFrom(state).settings().preset;
            lua_pushlstring(state, name.data(), name.size());
            return 1;
        }

        int getPresets(lua_State *state) {
            const auto &names = GraphicsService::presetNames();
            lua_createtable(state, static_cast<int>(names.size()), 0);
            int index = 1;
            for (const std::string &name : names) {
                lua_pushlstring(state, name.data(), name.size());
                lua_rawseti(state, -2, index++);
            }
            return 1;
        }

        int applyPreset(lua_State *state) {
            return pushResult(state, serviceFrom(state).applyPreset(luaL_checkstring(state, 2)));
        }

        int getAntiAliasing(lua_State *state) {
            const std::string_view name = GraphicsService::antiAliasingName(serviceFrom(state).settings().antiAliasing);
            lua_pushlstring(state, name.data(), name.size());
            return 1;
        }

        int setAntiAliasing(lua_State *state) {
            return pushResult(state, serviceFrom(state).setAntiAliasing(luaL_checkstring(state, 2)));
        }

        int getRenderScale(lua_State *state) {
            lua_pushnumber(state, serviceFrom(state).settings().renderScale);
            return 1;
        }

        int setRenderScale(lua_State *state) {
            return pushResult(state, serviceFrom(state).setRenderScale(static_cast<float>(luaL_checknumber(state, 2))));
        }

        int getShadowResolution(lua_State *state) {
            lua_pushnumber(state, serviceFrom(state).settings().shadowResolution);
            return 1;
        }

        int setShadowResolution(lua_State *state) {
            const double value = luaL_checknumber(state, 2);
            return pushResult(state, value >= 0.0 && value <= 65536.0 &&
                                         serviceFrom(state).setShadowResolution(static_cast<unsigned>(value)));
        }

        int getFoliageDetail(lua_State *state) {
            lua_pushnumber(state, serviceFrom(state).settings().foliageDetail);
            return 1;
        }

        int setFoliageDetail(lua_State *state) {
            return pushResult(state, serviceFrom(state).setFoliageDetail(static_cast<float>(luaL_checknumber(state, 2))));
        }

        int getTerrainDetail(lua_State *state) {
            lua_pushnumber(state, serviceFrom(state).settings().terrainDetail);
            return 1;
        }

        int setTerrainDetail(lua_State *state) {
            return pushResult(state, serviceFrom(state).setTerrainDetail(static_cast<float>(luaL_checknumber(state, 2))));
        }

        int getTaaFeedback(lua_State *state) {
            lua_pushnumber(state, serviceFrom(state).settings().taaFeedback);
            return 1;
        }

        int setTaaFeedback(lua_State *state) {
            return pushResult(state, serviceFrom(state).setTaaFeedback(static_cast<float>(luaL_checknumber(state, 2))));
        }

        int getSharpness(lua_State *state) {
            lua_pushnumber(state, serviceFrom(state).settings().sharpness);
            return 1;
        }

        int setSharpness(lua_State *state) {
            return pushResult(state, serviceFrom(state).setSharpness(static_cast<float>(luaL_checknumber(state, 2))));
        }

        int getEffect(lua_State *state) {
            const auto value = serviceFrom(state).effect(luaL_checkstring(state, 2));
            if (!value)
                luaL_error(state, "unknown graphics effect: %s", lua_tostring(state, 2));
            lua_pushboolean(state, *value ? 1 : 0);
            return 1;
        }

        int setEffect(lua_State *state) {
            return pushResult(state, serviceFrom(state).setEffect(luaL_checkstring(state, 2), luaL_checkboolean(state, 3)));
        }

        // A plain table of everything, for saving to disk; SetSettings takes one back.
        int getSettings(lua_State *state) {
            const GraphicsSettings s = serviceFrom(state).settings();
            lua_createtable(state, 0, 16);
            const auto text = [&](const char *key, const std::string_view value) {
                lua_pushlstring(state, value.data(), value.size());
                lua_setfield(state, -2, key);
            };
            const auto number = [&](const char *key, const double value) {
                lua_pushnumber(state, value);
                lua_setfield(state, -2, key);
            };
            const auto flag = [&](const char *key, const bool value) {
                lua_pushboolean(state, value ? 1 : 0);
                lua_setfield(state, -2, key);
            };
            text("Preset", s.preset);
            text("AntiAliasing", GraphicsService::antiAliasingName(s.antiAliasing));
            number("TaaFeedback", s.taaFeedback);
            number("Sharpness", s.sharpness);
            number("RenderScale", s.renderScale);
            number("ShadowResolution", s.shadowResolution);
            number("FoliageDetail", s.foliageDetail);
            number("TerrainDetail", s.terrainDetail);
            flag("Bloom", s.bloom);
            flag("AmbientOcclusion", s.ambientOcclusion);
            flag("Reflections", s.reflections);
            flag("SunRays", s.sunRays);
            flag("MotionBlur", s.motionBlur);
            flag("DepthOfField", s.depthOfField);
            return 1;
        }

        int setSettings(lua_State *state) {
            luaL_checktype(state, 2, LUA_TTABLE);
            GraphicsService &service = serviceFrom(state);
            GraphicsSettings s = service.settings();
            const auto number = [&](const char *key, auto &target) {
                lua_getfield(state, 2, key);
                if (lua_isnumber(state, -1))
                    target = static_cast<std::remove_reference_t<decltype(target)>>(lua_tonumber(state, -1));
                lua_pop(state, 1);
            };
            const auto flag = [&](const char *key, bool &target) {
                lua_getfield(state, 2, key);
                if (lua_isboolean(state, -1))
                    target = lua_toboolean(state, -1) != 0;
                lua_pop(state, 1);
            };
            lua_getfield(state, 2, "AntiAliasing");
            if (lua_isstring(state, -1)) {
                if (const auto mode = GraphicsService::parseAntiAliasing(lua_tostring(state, -1)))
                    s.antiAliasing = *mode;
                else
                    luaL_error(state, "unknown anti-aliasing mode: %s", lua_tostring(state, -1));
            }
            lua_pop(state, 1);
            number("TaaFeedback", s.taaFeedback);
            number("Sharpness", s.sharpness);
            number("RenderScale", s.renderScale);
            number("ShadowResolution", s.shadowResolution);
            number("FoliageDetail", s.foliageDetail);
            number("TerrainDetail", s.terrainDetail);
            flag("Bloom", s.bloom);
            flag("AmbientOcclusion", s.ambientOcclusion);
            flag("Reflections", s.reflections);
            flag("SunRays", s.sunRays);
            flag("MotionBlur", s.motionBlur);
            flag("DepthOfField", s.depthOfField);
            service.setSettings(std::move(s));   // clamps to the legal ranges
            return 0;
        }

        void setMethod(lua_State *state, GraphicsService *service, const char *name, lua_CFunction function) {
            lua_pushlightuserdata(state, service);
            lua_pushcclosure(state, function, name, 1);
            lua_setfield(state, -2, name);
        }
    }

    void installGraphicsService(lua_State *state, GraphicsService &service) {
        lua_getglobal(state, "game");
        if (!lua_istable(state, -1)) {
            lua_pop(state, 1);
            return;
        }
        lua_newtable(state);
        setMethod(state, &service, "GetPreset", getPreset);
        setMethod(state, &service, "GetPresets", getPresets);
        setMethod(state, &service, "ApplyPreset", applyPreset);
        setMethod(state, &service, "GetAntiAliasing", getAntiAliasing);
        setMethod(state, &service, "SetAntiAliasing", setAntiAliasing);
        setMethod(state, &service, "GetRenderScale", getRenderScale);
        setMethod(state, &service, "SetRenderScale", setRenderScale);
        setMethod(state, &service, "GetShadowResolution", getShadowResolution);
        setMethod(state, &service, "SetShadowResolution", setShadowResolution);
        setMethod(state, &service, "GetFoliageDetail", getFoliageDetail);
        setMethod(state, &service, "SetFoliageDetail", setFoliageDetail);
        setMethod(state, &service, "GetTerrainDetail", getTerrainDetail);
        setMethod(state, &service, "SetTerrainDetail", setTerrainDetail);
        setMethod(state, &service, "GetTaaFeedback", getTaaFeedback);
        setMethod(state, &service, "SetTaaFeedback", setTaaFeedback);
        setMethod(state, &service, "GetSharpness", getSharpness);
        setMethod(state, &service, "SetSharpness", setSharpness);
        setMethod(state, &service, "GetEffect", getEffect);
        setMethod(state, &service, "SetEffect", setEffect);
        setMethod(state, &service, "GetSettings", getSettings);
        setMethod(state, &service, "SetSettings", setSettings);
        lua_setreadonly(state, -1, true);
        // game.GraphicsService is the name GetService finds; game.Graphics the short one.
        lua_pushvalue(state, -1);
        lua_setfield(state, -3, "GraphicsService");
        lua_setfield(state, -2, "Graphics");
        lua_pop(state, 1);
    }
}
