#include "engine/scripting/detail/value_bridge.hxx"

#include <cmath>
#include <new>
#include <string_view>

#include "lua.h"
#include "lualib.h"

namespace york::engine::scripting::detail {
    namespace {
        constexpr const char *quaternionMeta = "York.Quaternion";
        constexpr const char *frameMeta = "York.PFrame";
        constexpr const char *colorMeta = "York.Color3";

        int colorNew(lua_State *state) {
            const glm::vec3 color{static_cast<float>(luaL_checknumber(state, 1)),
                                  static_cast<float>(luaL_checknumber(state, 2)),
                                  static_cast<float>(luaL_checknumber(state, 3))};
            if (!std::isfinite(color.x) || !std::isfinite(color.y) || !std::isfinite(color.z) ||
                color.x < 0 || color.x > 1 || color.y < 0 || color.y > 1 || color.z < 0 || color.z > 1)
                luaL_error(state, "Color3 components must be finite and in [0, 1]");
            pushColor(state, color);
            return 1;
        }

        int colorIndex(lua_State *state) {
            const glm::vec3 color = checkColor(state, 1);
            const std::string_view key{luaL_checkstring(state, 2)};
            if (key == "R") lua_pushnumber(state, color.x);
            else if (key == "G") lua_pushnumber(state, color.y);
            else if (key == "B") lua_pushnumber(state, color.z);
            else luaL_error(state, "unknown Color3 property");
            return 1;
        }

        glm::vec3 checkVector(lua_State *state, int index) {
            const auto *value = luaL_checkvector(state, index);
            const glm::vec3 result{value[0], value[1], value[2]};
            if (!std::isfinite(result.x) || !std::isfinite(result.y) || !std::isfinite(result.z))
                luaL_error(state, "Vector3 must be finite");
            return result;
        }

        template <typename T>
        T &checkTagged(lua_State *state, int index, int tag, const char *name) {
            void *value = lua_touserdatatagged(state, index, tag);
            if (!value) luaL_typeerrorL(state, index, name);
            return *static_cast<T *>(value);
        }

        template <typename T>
        void pushTagged(lua_State *state, int tag, const T &value) {
            new (lua_newuserdatataggedwithmetatable(state, sizeof(T), tag)) T{value};
        }

        void pushQuaternion(lua_State *state, glm::quat value) {
            pushTagged(state, QuaternionUserdata, value);
        }

        void pushVector(lua_State *state, glm::vec3 value) {
            lua_pushvector(state, value.x, value.y, value.z);
        }

        int quaternionNew(lua_State *state) {
            // Components follow GLM's w, x, y, z order and normalize on entry.
            const glm::quat value{static_cast<float>(luaL_checknumber(state, 1)),
                                  static_cast<float>(luaL_checknumber(state, 2)),
                                  static_cast<float>(luaL_checknumber(state, 3)),
                                  static_cast<float>(luaL_checknumber(state, 4))};
            const float lengthSquared = glm::dot(value, value);
            if (!std::isfinite(lengthSquared) || lengthSquared <= 1e-12f)
                luaL_error(state, "Quaternion must be finite and nonzero");
            pushQuaternion(state, glm::normalize(value));
            return 1;
        }

        int quaternionIndex(lua_State *state) {
            const glm::quat value = checkQuaternion(state, 1);
            const char *key = luaL_checkstring(state, 2);
            switch (key[0] != '\0' && key[1] == '\0' ? key[0] : '\0') {
                case 'W': lua_pushnumber(state, value.w); break;
                case 'X': lua_pushnumber(state, value.x); break;
                case 'Y': lua_pushnumber(state, value.y); break;
                case 'Z': lua_pushnumber(state, value.z); break;
                default: luaL_error(state, "unknown Quaternion property");
            }
            return 1;
        }

        int frameNew(lua_State *state) {
            PFrame frame;
            if (!lua_isnoneornil(state, 1)) frame.position = checkVector(state, 1);
            if (!lua_isnoneornil(state, 2)) frame.rotation = checkQuaternion(state, 2);
            pushPFrame(state, frame);
            return 1;
        }

        int frameIndex(lua_State *state) {
            const PFrame frame = checkPFrame(state, 1);
            const std::string_view key{luaL_checkstring(state, 2)};
            if (key == "Position") pushVector(state, frame.position);
            else if (key == "Rotation") pushQuaternion(state, frame.rotation);
            else luaL_error(state, "unknown PFrame property");
            return 1;
        }

        glm::quat checkedQuaternion(lua_State *state, const glm::quat &value) {
            if (!std::isfinite(value.w) || !std::isfinite(value.x) || !std::isfinite(value.y) ||
                !std::isfinite(value.z) || glm::dot(value, value) <= 1e-12f)
                luaL_error(state, "Quaternion must be finite and nonzero");
            return glm::normalize(value);
        }

        int quaternionFromEuler(lua_State *state) {
            // Intrinsic yaw-pitch-roll in radians. Yaw is about +Y, pitch about
            // +X, and roll about +Z, matching the camera and rig conventions.
            const float yaw = static_cast<float>(luaL_checknumber(state, 1));
            const float pitch = static_cast<float>(luaL_checknumber(state, 2));
            const float roll = static_cast<float>(luaL_checknumber(state, 3));
            if (!std::isfinite(yaw) || !std::isfinite(pitch) || !std::isfinite(roll))
                luaL_error(state, "Euler angles must be finite");
            const glm::quat value = glm::angleAxis(yaw, glm::vec3{0, 1, 0}) *
                                    glm::angleAxis(pitch, glm::vec3{1, 0, 0}) *
                                    glm::angleAxis(roll, glm::vec3{0, 0, 1});
            pushQuaternion(state, glm::normalize(value));
            return 1;
        }

        int quaternionFromAxisAngle(lua_State *state) {
            const glm::vec3 axis = checkVector(state, 1);
            const float angle = static_cast<float>(luaL_checknumber(state, 2));
            if (!std::isfinite(angle) || glm::length(axis) <= 1e-6f)
                luaL_error(state, "axis must be nonzero and angle finite");
            pushQuaternion(state, glm::angleAxis(angle, glm::normalize(axis)));
            return 1;
        }

        int quaternionAlignY(lua_State *state) {
            // Builds the shortest stable orientation whose local +Y points along
            // the requested direction. The reference axis is switched near the
            // poles so limbs pointing straight down remain well defined.
            const glm::vec3 direction = checkVector(state, 1);
            if (glm::length(direction) <= 1e-6f) luaL_error(state, "direction must be nonzero");
            const glm::vec3 y = glm::normalize(direction);
            const glm::vec3 reference = std::abs(y.y) > 0.99f
                ? glm::vec3{0, 0, 1} : glm::vec3{0, 1, 0};
            const glm::vec3 x = glm::normalize(glm::cross(reference, y));
            const glm::vec3 z = glm::cross(x, y);
            pushQuaternion(state, glm::normalize(glm::quat_cast(glm::mat3{x, y, z})));
            return 1;
        }

        int quaternionMul(lua_State *state) {
            pushQuaternion(state, checkedQuaternion(state,
                checkQuaternion(state, 1) * checkQuaternion(state, 2)));
            return 1;
        }

        // What a script would write with the components, in one call: characters
        // do these thousands of times a tick. A Quaternion is always unit length.
        int quaternionConjugate(lua_State *state) {
            pushQuaternion(state, checkedQuaternion(state, glm::conjugate(checkQuaternion(state, 1))));
            return 1;
        }

        int quaternionNormalize(lua_State *state) {
            pushQuaternion(state, checkedQuaternion(state, checkQuaternion(state, 1)));
            return 1;
        }

        int quaternionRotate(lua_State *state) {
            const glm::quat q = checkQuaternion(state, 1);
            const glm::vec3 v = checkVector(state, 2);
            const glm::vec3 axis{q.x, q.y, q.z};
            pushVector(state, v + glm::cross(axis, glm::cross(axis, v) + v * q.w) * 2.0f);
            return 1;
        }

        int quaternionDot(lua_State *state) {
            const glm::dquat a{checkQuaternion(state, 1)}, b{checkQuaternion(state, 2)};
            lua_pushnumber(state, a.w * b.w + a.x * b.x + a.y * b.y + a.z * b.z);
            return 1;
        }

        // Axis times angle (radians) of the short way round.
        int quaternionLog(lua_State *state) {
            glm::dquat q{checkQuaternion(state, 1)};
            if (q.w < 0.0) q = -q;
            const double s = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z);
            const double k = s < 1e-9 ? 0.0 : 2.0 * std::atan2(s, q.w) / s;
            pushVector(state, glm::vec3{glm::dvec3{q.x, q.y, q.z} * k});
            return 1;
        }

        int quaternionLookAt(lua_State *state) {
            // The camera looks down local -Z, matching glm::quatLookAtRH and the
            // renderer's view convention.
            const glm::vec3 forward = checkVector(state, 1);
            const glm::vec3 up = checkVector(state, 2);
            if (glm::length(forward) <= 1e-6f || glm::length(up) <= 1e-6f)
                luaL_error(state, "forward and up must be nonzero");
            const glm::vec3 normalizedForward = glm::normalize(forward);
            const glm::vec3 normalizedUp = glm::normalize(up);
            if (glm::length(glm::cross(normalizedForward, normalizedUp)) <= 1e-5f)
                luaL_error(state, "forward and up must not be parallel");
            pushQuaternion(state, glm::normalize(glm::quatLookAtRH(normalizedForward, normalizedUp)));
            return 1;
        }

        void installType(lua_State *state, const char *metatable, int tag, lua_CFunction index,
                         const char *global, lua_CFunction constructor) {
            luaL_newmetatable(state, metatable);
            lua_pushcfunction(state, index, nullptr);
            lua_setfield(state, -2, "__index");
            lua_pushstring(state, "locked");
            lua_setfield(state, -2, "__metatable");
            lua_setreadonly(state, -1, true);
            lua_setuserdatametatable(state, tag);
            lua_newtable(state);
            lua_pushcfunction(state, constructor, nullptr);
            lua_setfield(state, -2, "new");
            lua_setglobal(state, global);
        }
    }

    glm::vec3 checkColor(lua_State *state, int index) {
        return checkTagged<glm::vec3>(state, index, Color3Userdata, colorMeta);
    }

    void pushColor(lua_State *state, glm::vec3 color) {
        pushTagged(state, Color3Userdata, color);
    }

    PFrame checkPFrame(lua_State *state, int index) {
        return checkTagged<PFrame>(state, index, PFrameUserdata, frameMeta);
    }

    glm::quat checkQuaternion(lua_State *state, int index) {
        return checkTagged<glm::quat>(state, index, QuaternionUserdata, quaternionMeta);
    }

    void pushPFrame(lua_State *state, PFrame frame) {
        pushTagged(state, PFrameUserdata, frame);
    }

    void pushRotation(lua_State *state, const glm::quat rotation) {
        pushQuaternion(state, rotation);
    }

    void installValues(lua_State *state) {
        installType(state, quaternionMeta, QuaternionUserdata, quaternionIndex, "Quaternion", quaternionNew);
        installType(state, frameMeta, PFrameUserdata, frameIndex, "PFrame", frameNew);
        installType(state, colorMeta, Color3Userdata, colorIndex, "Color3", colorNew);

        lua_getglobal(state, "Quaternion");
        lua_pushcfunction(state, quaternionFromEuler, "Quaternion.fromEuler");
        lua_setfield(state, -2, "fromEuler");
        lua_pushcfunction(state, quaternionFromAxisAngle, "Quaternion.fromAxisAngle");
        lua_setfield(state, -2, "fromAxisAngle");
        lua_pushcfunction(state, quaternionAlignY, "Quaternion.alignY");
        lua_setfield(state, -2, "alignY");
        lua_pushcfunction(state, quaternionMul, "Quaternion.mul");
        lua_setfield(state, -2, "mul");
        lua_pushcfunction(state, quaternionConjugate, "Quaternion.conjugate");
        lua_setfield(state, -2, "conjugate");
        lua_pushcfunction(state, quaternionNormalize, "Quaternion.normalize");
        lua_setfield(state, -2, "normalize");
        lua_pushcfunction(state, quaternionRotate, "Quaternion.rotate");
        lua_setfield(state, -2, "rotate");
        lua_pushcfunction(state, quaternionDot, "Quaternion.dot");
        lua_setfield(state, -2, "dot");
        lua_pushcfunction(state, quaternionLog, "Quaternion.log");
        lua_setfield(state, -2, "log");
        lua_pushcfunction(state, quaternionLookAt, "Quaternion.lookAt");
        lua_setfield(state, -2, "lookAt");
        lua_pop(state, 1);
    }
}
