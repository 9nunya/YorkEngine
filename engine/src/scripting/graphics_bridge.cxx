#include "engine/scripting/detail/graphics_bridge.hxx"

#include <cmath>
#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>

#include "engine/image/png_writer.hxx"
#include "engine/render/camera_instance.hxx"
#include "engine/render/graphics_service.hxx"
#include "engine/scripting/detail/instance_bridge.hxx"
#include "engine/scripting/detail/value_bridge.hxx"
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
            number("PixelBudget", s.pixelBudget);
            number("LampShadowResolution", s.lampShadowResolution);
            number("ModelDetail", s.modelDetail);
            flag("Bloom", s.bloom);
            flag("AmbientOcclusion", s.ambientOcclusion);
            flag("Reflections", s.reflections);
            flag("SunRays", s.sunRays);
            flag("SoftShadows", s.softShadows);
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
            number("PixelBudget", s.pixelBudget);
            number("LampShadowResolution", s.lampShadowResolution);
            number("ModelDetail", s.modelDetail);
            flag("Bloom", s.bloom);
            flag("AmbientOcclusion", s.ambientOcclusion);
            flag("Reflections", s.reflections);
            flag("SunRays", s.sunRays);
            flag("SoftShadows", s.softShadows);
            flag("MotionBlur", s.motionBlur);
            flag("DepthOfField", s.depthOfField);
            service.setSettings(std::move(s));   // clamps to the legal ranges
            return 0;
        }

        // ---- Captures: game.Graphics:Capture / :Screenshot and Image ------

        constexpr const char *imageMeta = "YorkImage";

        struct ImageUserdata {
            std::shared_ptr<const CameraCapture> pixels;
            GraphicsService *service{};
        };

        // Native errors become Luau errors with the same message. The message
        // is copied out first: luaL_error does not return, so nothing on this
        // frame may need destroying when it fires.
        template <typename Function>
        auto guarded(lua_State *state, Function &&function) -> decltype(function()) {
            std::string message;
            try {
                return function();
            } catch (const std::exception &error) {
                message = error.what();
            }
            luaL_error(state, "%s", message.c_str());
            std::terminate();   // unreachable: luaL_error does not return
        }

        const ImageUserdata &checkImage(lua_State *state, const int index) {
            return *static_cast<ImageUserdata *>(luaL_checkudata(state, index, imageMeta));
        }

        void pushImage(lua_State *state, GraphicsService &service, CameraCapture capture) {
            auto *storage = lua_newuserdatadtor(state, sizeof(ImageUserdata), [](lua_State *, void *value) {
                static_cast<ImageUserdata *>(value)->~ImageUserdata();
            });
            new (storage) ImageUserdata{std::make_shared<const CameraCapture>(std::move(capture)), &service};
            luaL_getmetatable(state, imageMeta);
            lua_setmetatable(state, -2);
        }

        // nil (the current camera) or a Camera instance.
        const CameraInstance *optCamera(lua_State *state, const int index) {
            if (lua_isnoneornil(state, index))
                return nullptr;
            Instance *instance = InstanceBridge::instanceAt(state, index);
            const auto *camera = dynamic_cast<const CameraInstance *>(instance);
            if (camera == nullptr)
                luaL_error(state, "argument #%d must be a Camera (or nil for the current camera)", index - 1);
            return camera;
        }

        std::uint32_t optSize(lua_State *state, const int index) {
            if (lua_isnoneornil(state, index))
                return 0;
            const double value = luaL_checknumber(state, index);
            if (!std::isfinite(value) || value < 1.0 || value > 8192.0)
                luaL_error(state, "capture size must be between 1 and 8192 pixels");
            return static_cast<std::uint32_t>(value);
        }

        // Graphics:Capture(camera?, width?, height?, includeUi?) -> Image
        int capture(lua_State *state) {
            GraphicsService &service = serviceFrom(state);
            const CameraInstance *camera = optCamera(state, 2);
            const std::uint32_t width = optSize(state, 3);
            const std::uint32_t height = optSize(state, 4);
            const bool includeUi = lua_toboolean(state, 5) != 0;
            CameraCapture image = guarded(state, [&] { return service.capture(camera, width, height, includeUi); });
            pushImage(state, service, std::move(image));
            return 1;
        }

        std::string saveCapture(lua_State *state, GraphicsService &service, const CameraCapture &image,
                                const char *path) {
            return guarded(state, [&] {
                const auto target = service.resolveCapturePath(path);
                image::writePng(target, image.width, image.height, image.rgba);
                return target.string();
            });
        }

        // Graphics:Screenshot(path, camera?, width?, height?, includeUi?) -> string (the file written)
        int screenshot(lua_State *state) {
            GraphicsService &service = serviceFrom(state);
            const char *path = luaL_checkstring(state, 2);
            const CameraInstance *camera = optCamera(state, 3);
            const std::uint32_t width = optSize(state, 4);
            const std::uint32_t height = optSize(state, 5);
            const bool includeUi = lua_toboolean(state, 6) != 0;
            const CameraCapture image = guarded(state, [&] { return service.capture(camera, width, height, includeUi); });
            const std::string written = saveCapture(state, service, image, path);
            lua_pushlstring(state, written.data(), written.size());
            return 1;
        }

        glm::vec3 texel(const CameraCapture &image, const std::size_t index) {
            return glm::vec3{image.rgba[index], image.rgba[index + 1], image.rgba[index + 2]} / 255.0f;
        }

        // Image:GetPixel(x, y) -> Color3, with (0, 0) the top-left pixel.
        int imageGetPixel(lua_State *state) {
            const CameraCapture &image = *checkImage(state, 1).pixels;
            const double x = luaL_checknumber(state, 2);
            const double y = luaL_checknumber(state, 3);
            if (!(x >= 0.0 && y >= 0.0 && x < image.width && y < image.height))
                luaL_error(state, "pixel (%g, %g) is outside the %ux%u image", x, y, image.width, image.height);
            const std::size_t index = (static_cast<std::size_t>(y) * image.width + static_cast<std::size_t>(x)) * 4;
            detail::pushColor(state, texel(image, index));
            return 1;
        }

        // Image:Average() -> Color3, the mean colour of every pixel.
        int imageAverage(lua_State *state) {
            const CameraCapture &image = *checkImage(state, 1).pixels;
            std::uint64_t sum[3]{};
            for (std::size_t i = 0; i + 3 < image.rgba.size(); i += 4)
                for (int c = 0; c < 3; ++c) sum[c] += image.rgba[i + c];
            const double count = std::max<double>(1.0, static_cast<double>(image.rgba.size() / 4)) * 255.0;
            detail::pushColor(state, glm::vec3{static_cast<float>(sum[0] / count), static_cast<float>(sum[1] / count),
                                               static_cast<float>(sum[2] / count)});
            return 1;
        }

        // Image:Difference(other) -> number: mean absolute channel difference,
        // 0 (identical) .. 1. Both images must be the same size.
        int imageDifference(lua_State *state) {
            const CameraCapture &a = *checkImage(state, 1).pixels;
            const CameraCapture &b = *checkImage(state, 2).pixels;
            if (a.width != b.width || a.height != b.height)
                luaL_error(state, "cannot compare a %ux%u image with a %ux%u one", a.width, a.height, b.width, b.height);
            std::uint64_t total = 0;
            for (std::size_t i = 0; i + 3 < a.rgba.size(); i += 4)
                for (int c = 0; c < 3; ++c)
                    total += static_cast<std::uint64_t>(std::abs(int{a.rgba[i + c]} - int{b.rgba[i + c]}));
            const double samples = std::max<double>(1.0, static_cast<double>(a.rgba.size() / 4) * 3.0);
            lua_pushnumber(state, static_cast<double>(total) / (samples * 255.0));
            return 1;
        }

        // Image:Save(path) -> string, the file written (PNG, under the project
        // folder; ".png" is added when the path has no extension).
        int imageSave(lua_State *state) {
            const ImageUserdata &image = checkImage(state, 1);
            const std::string written = saveCapture(state, *image.service, *image.pixels, luaL_checkstring(state, 2));
            lua_pushlstring(state, written.data(), written.size());
            return 1;
        }

        int imageIndex(lua_State *state) {
            const ImageUserdata &image = checkImage(state, 1);
            const std::string_view key = luaL_checkstring(state, 2);
            if (key == "Width") { lua_pushnumber(state, image.pixels->width); return 1; }
            if (key == "Height") { lua_pushnumber(state, image.pixels->height); return 1; }
            luaL_getmetatable(state, imageMeta);
            lua_getfield(state, -1, "methods");
            lua_getfield(state, -1, key.data());
            if (lua_isnil(state, -1))
                luaL_error(state, "%s is not a valid member of Image", key.data());
            return 1;
        }

        int imageToString(lua_State *state) {
            const ImageUserdata &image = checkImage(state, 1);
            lua_pushfstring(state, "Image(%ux%u)", image.pixels->width, image.pixels->height);
            return 1;
        }

        void installImageType(lua_State *state) {
            if (luaL_newmetatable(state, imageMeta) == 0) {
                lua_pop(state, 1);
                return;
            }
            lua_newtable(state);
            lua_pushcfunction(state, imageGetPixel, "GetPixel");
            lua_setfield(state, -2, "GetPixel");
            lua_pushcfunction(state, imageAverage, "Average");
            lua_setfield(state, -2, "Average");
            lua_pushcfunction(state, imageDifference, "Difference");
            lua_setfield(state, -2, "Difference");
            lua_pushcfunction(state, imageSave, "Save");
            lua_setfield(state, -2, "Save");
            lua_setfield(state, -2, "methods");
            lua_pushcfunction(state, imageIndex, "__index");
            lua_setfield(state, -2, "__index");
            lua_pushcfunction(state, imageToString, "__tostring");
            lua_setfield(state, -2, "__tostring");
            lua_pushstring(state, "Image");
            lua_setfield(state, -2, "__type");
            lua_pushstring(state, "locked");
            lua_setfield(state, -2, "__metatable");
            lua_pop(state, 1);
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
        installImageType(state);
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
        setMethod(state, &service, "Capture", capture);
        setMethod(state, &service, "Screenshot", screenshot);
        lua_setreadonly(state, -1, true);
        // game.GraphicsService is the name GetService finds; game.Graphics the short one.
        lua_pushvalue(state, -1);
        lua_setfield(state, -3, "GraphicsService");
        lua_setfield(state, -2, "Graphics");
        lua_pop(state, 1);
    }
}
