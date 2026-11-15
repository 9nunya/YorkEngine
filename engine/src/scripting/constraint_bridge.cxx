#include "engine/scripting/detail/constraint_bridge.hxx"
#include "engine/scripting/detail/value_bridge.hxx"

#include <stdexcept>
#include <string_view>

#include "engine/physics/instances/constraints/ball_socket_constraint.hxx"
#include "engine/physics/instances/constraints/hinge_constraint.hxx"
#include "engine/physics/instances/constraints/motor_constraint.hxx"
#include "engine/physics/instances/constraints/prismatic_constraint.hxx"
#include "engine/physics/instances/constraints/spring_constraint.hxx"
#include "lua.h"
#include "lualib.h"

namespace york::engine::scripting::detail {
    namespace {
        template <typename T>
        T &require(lua_State *state) {
            auto *value = dynamic_cast<T *>(&checkInstance(state, 1));
            if (!value) luaL_error(state, "method does not apply to this Instance");
            return *value;
        }

        // Preserve the native API's atomic groups: setters validate the whole
        // configuration before changing any fields or notifying the simulation.
        int setBreakThresholds(lua_State *state) {
            auto &constraint = require<Constraint>(state);
            const float force = static_cast<float>(luaL_checknumber(state, 2));
            const float torque = static_cast<float>(luaL_checknumber(state, 3));
            try { constraint.setBreakThresholds(force, torque); }
            catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
            return 0;
        }

        int setSpring(lua_State *state) {
            auto &spring = require<SpringConstraint>(state);
            const float length = static_cast<float>(luaL_checknumber(state, 2));
            const float stiffness = static_cast<float>(luaL_checknumber(state, 3));
            const float damping = static_cast<float>(luaL_checknumber(state, 4));
            const float maxForce = static_cast<float>(luaL_checknumber(state, 5));
            try { spring.setSpring(length, stiffness, damping, maxForce); }
            catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
            return 0;
        }

        int setLimits(lua_State *state) {
            Instance &instance = checkInstance(state, 1);
            if (auto *ball = dynamic_cast<BallSocketConstraint *>(&instance)) {
                const bool enabled = luaL_checkboolean(state, 2);
                const float swing = static_cast<float>(luaL_checknumber(state, 3));
                const float lower = static_cast<float>(luaL_checknumber(state, 4));
                const float upper = static_cast<float>(luaL_checknumber(state, 5));
                try { ball->setLimits(enabled, swing, lower, upper); }
                catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
            } else if (auto *hinge = dynamic_cast<HingeConstraint *>(&instance)) {
                const bool enabled = luaL_checkboolean(state, 2);
                const float lower = static_cast<float>(luaL_checknumber(state, 3));
                const float upper = static_cast<float>(luaL_checknumber(state, 4));
                try { hinge->setLimits(enabled, lower, upper); }
                catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
            } else if (auto *slider = dynamic_cast<PrismaticConstraint *>(&instance)) {
                const bool enabled = luaL_checkboolean(state, 2);
                const float lower = static_cast<float>(luaL_checknumber(state, 3));
                const float upper = static_cast<float>(luaL_checknumber(state, 4));
                try { slider->setLimits(enabled, lower, upper); }
                catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
            } else if (auto *motor = dynamic_cast<MotorConstraint *>(&instance)) {
                const float force = static_cast<float>(luaL_checknumber(state, 2));
                const float torque = static_cast<float>(luaL_checknumber(state, 3));
                try { motor->setLimits(force, torque); }
                catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
            } else luaL_error(state, "method does not apply to this Instance");
            return 0;
        }

        int setMotor(lua_State *state) {
            Instance &instance = checkInstance(state, 1);
            const bool enabled = luaL_checkboolean(state, 2);
            const float speed = static_cast<float>(luaL_checknumber(state, 3));
            const float cap = static_cast<float>(luaL_checknumber(state, 4));
            try {
                if (auto *hinge = dynamic_cast<HingeConstraint *>(&instance)) hinge->setMotor(enabled, speed, cap);
                else if (auto *slider = dynamic_cast<PrismaticConstraint *>(&instance)) slider->setMotor(enabled, speed, cap);
                else luaL_error(state, "method does not apply to this Instance");
            } catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
            return 0;
        }

        int setTarget(lua_State *state) {
            auto &motor = require<MotorConstraint>(state);
            const PFrame target = checkPFrame(state, 2);
            try { motor.setTarget(target); }
            catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
            return 0;
        }

        int setResponse(lua_State *state) {
            auto &motor = require<MotorConstraint>(state);
            const float stiffness = static_cast<float>(luaL_checknumber(state, 2));
            const float damping = static_cast<float>(luaL_checknumber(state, 3));
            try { motor.setResponse(stiffness, damping); }
            catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
            return 0;
        }

        int setWorldRotation(lua_State *state) {
            auto &motor = require<MotorConstraint>(state);
            const glm::quat rotation = checkQuaternion(state, 2);
            try { motor.setWorldRotation(rotation); }
            catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
            return 0;
        }
    }

    bool pushConstraintMethod(lua_State *state, Instance &instance, std::string_view name) {
        lua_CFunction method = nullptr;
        if (name == "SetBreakThresholds" && dynamic_cast<Constraint *>(&instance)) method = setBreakThresholds;
        else if (name == "SetSpring" && dynamic_cast<SpringConstraint *>(&instance)) method = setSpring;
        else if (name == "SetLimits" && (dynamic_cast<HingeConstraint *>(&instance) ||
                 dynamic_cast<PrismaticConstraint *>(&instance) || dynamic_cast<BallSocketConstraint *>(&instance) ||
                 dynamic_cast<MotorConstraint *>(&instance))) method = setLimits;
        else if (name == "SetMotor" && (dynamic_cast<HingeConstraint *>(&instance) ||
                 dynamic_cast<PrismaticConstraint *>(&instance))) method = setMotor;
        else if (name == "SetResponse" && dynamic_cast<MotorConstraint *>(&instance)) method = setResponse;
        else if (name == "SetTarget" && dynamic_cast<MotorConstraint *>(&instance)) method = setTarget;
        else if (name == "SetWorldRotation" && dynamic_cast<MotorConstraint *>(&instance)) method = setWorldRotation;
        if (!method) return false;
        lua_pushcfunction(state, method, nullptr);
        return true;
    }
}
