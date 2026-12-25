#include "engine/scripting/detail/muscles_bridge.hxx"

#include <algorithm>
#include <cmath>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "engine/physics/instances/constraints/motor_constraint.hxx"
#include "engine/physics/instances/physical_instance.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/scripting/detail/constraint_bridge.hxx"
#include "engine/scripting/detail/value_bridge.hxx"
#include "lua.h"
#include "lualib.h"

namespace york::engine::scripting::detail {
    namespace {
        using physics::MuscleJoint;
        using physics::MuscleRig;

        // A figure's muscles live in the Simulation until Destroy: this only names them, so
        // one kept after they are gone is an error and not a dangling pointer.
        struct Muscles {
            physics::Simulation *simulation{};
            physics::MusclesHandle handle;
        };

        Muscles &checkMuscles(lua_State *state) {
            auto *muscles = static_cast<Muscles *>(lua_touserdatatagged(state, 1, MusclesUserdata));
            if (muscles == nullptr) luaL_typeerror(state, 1, "Muscles");
            return *muscles;
        }

        MuscleRig &checkRig(lua_State *state) {
            const Muscles &muscles = checkMuscles(state);
            MuscleRig *rig = muscles.simulation->muscles(muscles.handle);
            if (rig == nullptr) luaL_error(state, "these Muscles have been destroyed");
            return *rig;
        }

        MuscleJoint &checkJoint(lua_State *state) {
            MuscleRig &rig = checkRig(state);
            const int index = luaL_checkinteger(state, 2);
            if (index < 1 || static_cast<std::size_t>(index) > rig.joints.size())
                luaL_error(state, "there is no joint %d", index);
            return rig.joints[static_cast<std::size_t>(index) - 1];
        }

        // The fields of the table at `table` (an absolute index), checked, with errors that name them.
        double number(lua_State *state, const int table, const char *name) {
            lua_rawgetfield(state, table, name);
            int found = 0;
            const double value = lua_tonumberx(state, -1, &found);
            if (!found || !std::isfinite(value)) luaL_error(state, "%s must be a finite number", name);
            lua_pop(state, 1);
            return value;
        }
        double numberOr(lua_State *state, const int table, const char *name, const double otherwise) {
            lua_rawgetfield(state, table, name);
            const bool missing = lua_isnil(state, -1);
            lua_pop(state, 1);
            return missing ? otherwise : number(state, table, name);
        }
        glm::vec3 vector(lua_State *state, const int index, const char *name) {
            const float *value = lua_tovector(state, index);
            if (value == nullptr || !std::isfinite(value[0]) || !std::isfinite(value[1]) || !std::isfinite(value[2]))
                luaL_error(state, "%s must be a finite Vector3", name);
            return {value[0], value[1], value[2]};
        }
        glm::vec3 vectorField(lua_State *state, const int table, const char *name) {
            lua_rawgetfield(state, table, name);
            const glm::vec3 value = vector(state, -1, name);
            lua_pop(state, 1);
            return value;
        }
        glm::quat rotationField(lua_State *state, const int table, const char *name) {
            lua_rawgetfield(state, table, name);
            if (lua_touserdatatagged(state, -1, QuaternionUserdata) == nullptr) luaL_error(state, "%s must be a Quaternion", name);
            const glm::quat value = checkQuaternion(state, -1);
            lua_pop(state, 1);
            return value;
        }
        // Leaves the table on the stack and returns its index.
        int tableField(lua_State *state, const int table, const char *name) {
            lua_rawgetfield(state, table, name);
            if (!lua_istable(state, -1)) luaL_error(state, "%s must be a table", name);
            return lua_gettop(state);
        }
        // A bone's place in the list, from Luau's counting to ours.
        std::uint32_t bone(lua_State *state, const int index, const std::size_t bones, const char *name) {
            const double value = lua_tonumber(state, index);
            if (!(value >= 1.0 && value <= static_cast<double>(bones)) || value != std::floor(value))
                luaL_error(state, "%s must be the number of a bone", name);
            return static_cast<std::uint32_t>(value) - 1;
        }
        template <typename T>
        T *instanceField(lua_State *state, const int table, const char *name, const char *kind) {
            lua_rawgetfield(state, table, name);
            auto *found = lua_touserdatatagged(state, -1, InstanceUserdata) != nullptr
                              ? dynamic_cast<T *>(&checkInstance(state, lua_gettop(state))) : nullptr;
            if (found == nullptr) luaL_error(state, "%s must be a %s", name, kind);
            lua_pop(state, 1);
            return found;
        }

        // muscles:Drive(asks): what is asked of the joints from this tick on. Every list is by
        // joint, Spins and SpinHolds by bone; one left out leaves that as it was.
        int drive(lua_State *state) {
            MuscleRig &rig = checkRig(state);
            luaL_checktype(state, 2, LUA_TTABLE);
            const double substep = numberOr(state, 2, "Substep", rig.substep);
            const double softest = numberOr(state, 2, "Softest", rig.softest);
            if (substep <= 0.0 || softest < 0.0) luaL_error(state, "Substep must be positive and Softest not negative");
            const double goalTicks = numberOr(state, 2, "GoalTicks", 1.0);
            if (!(goalTicks >= 1.0 && goalTicks <= 240.0) || goalTicks != std::floor(goalTicks))
                luaL_error(state, "GoalTicks must be a whole number from 1 to 240");
            const double spinRate = numberOr(state, 2, "SpinRate", 0.0);
            if (spinRate < 0.0) luaL_error(state, "SpinRate must not be negative");
            const auto listed = [&](const char *name, auto &of, auto &&apply) {
                lua_rawgetfield(state, 2, name);
                if (!lua_isnil(state, -1)) {
                    if (!lua_istable(state, -1)) luaL_error(state, "%s must be a table", name);
                    for (std::size_t at = 0; at < of.size(); ++at) {
                        lua_rawgeti(state, -1, static_cast<int>(at) + 1);
                        apply(of[at], name);
                        lua_pop(state, 1);
                    }
                }
                lua_pop(state, 1);
            };
            const auto each = [&](const char *name, auto &&apply) { listed(name, rig.joints, apply); };
            const auto strength = [&](const char *name) {
                int found = 0;
                const double value = lua_tonumberx(state, -1, &found);
                if (!found || !std::isfinite(value) || value < 0.0)
                    luaL_error(state, "%s must hold a finite number, not negative, for every one", name);
                return value;
            };
            const auto given = [&] { return lua_toboolean(state, -1) != 0; }; // neither nil nor false
            const auto rotation = [&](const char *name) {
                if (lua_touserdatatagged(state, -1, QuaternionUserdata) == nullptr)
                    luaL_error(state, "%s must hold a Quaternion for every joint", name);
                return checkQuaternion(state, -1);
            };
            each("Targets", [&](MuscleJoint &joint, const char *name) {
                joint.target = rotation(name);
                joint.goalTicks = 0; // or the rest of the last goal would pull it away
            });
            each("Goals", [&](MuscleJoint &joint, const char *name) {
                joint.goal = rotation(name);
                joint.goalTicks = static_cast<std::uint32_t>(goalTicks);
            });
            each("Stiffness", [&](MuscleJoint &joint, const char *name) { joint.stiffness = strength(name); });
            each("Damping", [&](MuscleJoint &joint, const char *name) { joint.damping = strength(name); });
            each("Yield", [&](MuscleJoint &joint, const char *name) { joint.yield = given() ? std::min(strength(name), 1.0) : 0.0; });
            each("Torques", [&](MuscleJoint &joint, const char *name) {
                joint.torque = given() ? std::optional{vector(state, -1, name)} : std::nullopt;
            });
            each("Eased", [&](MuscleJoint &joint, const char *name) { joint.eased = given() ? vector(state, -1, name) : glm::vec3{0.0f}; });
            each("Loose", [&](MuscleJoint &joint, const char *) { joint.loose = given(); });
            each("Active", [&](MuscleJoint &joint, const char *) { joint.active = given(); });
            listed("Spins", rig.bones, [&](physics::MuscleBone &bone, const char *name) {
                bone.spin = given() ? vector(state, -1, name) : glm::vec3{0.0f};
            });
            listed("SpinHolds", rig.bones, [&](physics::MuscleBone &bone, const char *name) {
                bone.spinHold = given() ? std::min(strength(name), 1.0) : 0.0;
            });
            lua_rawgetfield(state, 2, "SpinRate");
            if (!lua_isnil(state, -1))
                for (physics::MuscleBone &bone : rig.bones) bone.spinRate = spinRate;
            lua_pop(state, 1);
            lua_rawgetfield(state, 2, "Compensate");
            if (!lua_isnil(state, -1)) rig.compensate = lua_toboolean(state, -1) != 0;
            rig.substep = substep;
            rig.softest = softest;
            return 0;
        }

        // muscles:GetDamping(joint): the damping its muscle had on the last tick, after the cap.
        int getDamping(lua_State *state) {
            lua_pushnumber(state, checkJoint(state).damped);
            return 1;
        }

        // muscles:GetDrive(joint): what its two motors were last told: the muscle's stiffness,
        // damping and target, then the zone's.
        int getDrive(lua_State *state) {
            const MuscleJoint &joint = checkJoint(state);
            for (const MuscleJoint::Command *command : {&joint.muscle, &joint.zone}) {
                lua_pushnumber(state, command->stiffness);
                lua_pushnumber(state, command->damping);
                pushRotation(state, command->target);
            }
            return 6;
        }

        int setEnabled(lua_State *state) {
            (void)checkRig(state);
            const Muscles &muscles = checkMuscles(state);
            muscles.simulation->setMusclesEnabled(muscles.handle, luaL_checkboolean(state, 2) != 0);
            return 0;
        }

        // Twice is allowed, as for an Instance.
        int destroy(lua_State *state) {
            const Muscles &muscles = checkMuscles(state);
            muscles.simulation->removeMuscles(muscles.handle);
            return 0;
        }
    }

    void installMuscles(lua_State *state) {
        luaL_newmetatable(state, "York.Muscles");
        lua_createtable(state, 0, 5);
        const std::pair<const char *, lua_CFunction> methods[] = {
            {"Drive", drive}, {"GetDamping", getDamping}, {"GetDrive", getDrive}, {"SetEnabled", setEnabled}, {"Destroy", destroy}};
        for (const auto &[name, function] : methods) {
            lua_pushcfunction(state, function, name);
            lua_setfield(state, -2, name);
        }
        lua_setreadonly(state, -1, true);
        lua_setfield(state, -2, "__index");
        lua_pushstring(state, "locked");
        lua_setfield(state, -2, "__metatable");
        lua_setreadonly(state, -1, true);
        lua_setuserdatametatable(state, MusclesUserdata);
    }

    int addMuscles(lua_State *state, physics::Simulation &simulation) {
        luaL_checktype(state, 2, LUA_TTABLE);
        lua_settop(state, 2);
        MuscleRig rig;
        rig.substep = numberOr(state, 2, "Substep", rig.substep);
        rig.softest = numberOr(state, 2, "Softest", rig.softest);
        rig.leadMost = numberOr(state, 2, "LeadMost", rig.leadMost);
        if (rig.substep <= 0.0 || rig.softest < 0.0 || rig.leadMost < 0.0)
            luaL_error(state, "Substep must be positive, Softest and LeadMost not negative");
        std::vector<PhysicalInstance *> parts;
        std::vector<std::pair<MotorConstraint *, MotorConstraint *>> motors;

        const int bones = tableField(state, 2, "Bones");
        const int boneCount = lua_objlen(state, bones);
        for (int at = 1; at <= boneCount; ++at) {
            lua_rawgeti(state, bones, at);
            if (!lua_istable(state, -1)) luaL_error(state, "Bones[%d] must be a table", at);
            const int entry = lua_gettop(state);
            parts.push_back(instanceField<PhysicalInstance>(state, entry, "Part", "part"));
            physics::MuscleBone made;
            made.mass = number(state, entry, "Mass");
            made.inertia = vectorField(state, entry, "Inertia");
            if (made.mass <= 0.0 || !(made.inertia.x > 0.0f && made.inertia.y > 0.0f && made.inertia.z > 0.0f))
                luaL_error(state, "Bones[%d]: Mass and Inertia must be positive", at);
            rig.bones.push_back(made);
            lua_pop(state, 1);
        }
        const int joints = tableField(state, 2, "Joints");
        const int jointCount = lua_objlen(state, joints);
        for (int at = 1; at <= jointCount; ++at) {
            lua_rawgeti(state, joints, at);
            if (!lua_istable(state, -1)) luaL_error(state, "Joints[%d] must be a table", at);
            const int entry = lua_gettop(state);
            MuscleJoint made;
            for (const auto &[name, into] : {std::pair{"Parent", &made.parent}, std::pair{"Child", &made.child}}) {
                lua_rawgetfield(state, entry, name);
                *into = bone(state, -1, rig.bones.size(), name);
                lua_pop(state, 1);
            }
            motors.emplace_back(instanceField<MotorConstraint>(state, entry, "Muscle", "MotorConstraint"),
                                instanceField<MotorConstraint>(state, entry, "Zone", "MotorConstraint"));
            made.parentFrame = rotationField(state, entry, "ParentFrame");
            made.childFrame = rotationField(state, entry, "ChildFrame");
            made.anchor = vectorField(state, entry, "Anchor");
            const int carried = tableField(state, entry, "Carried");
            for (int k = 1, count = lua_objlen(state, carried); k <= count; ++k) {
                lua_rawgeti(state, carried, k);
                made.carried.push_back(bone(state, -1, rig.bones.size(), "Carried"));
                lua_pop(state, 1);
            }
            lua_pop(state, 1);
            const int limit = tableField(state, entry, "Limit");
            made.limit = {number(state, limit, "Lower"), number(state, limit, "Upper"),
                          number(state, limit, "LowerZone"), number(state, limit, "UpperZone"),
                          number(state, limit, "Swing"), number(state, limit, "SwingZone"),
                          number(state, limit, "Strength"), number(state, limit, "Damping")};
            if (made.limit.lowerZone <= 0.0 || made.limit.upperZone <= 0.0 || made.limit.swingZone <= 0.0)
                luaL_error(state, "Joints[%d].Limit: zones must have a width", at);
            if (made.limit.strength < 0.0 || made.limit.damping < 0.0)
                luaL_error(state, "Joints[%d].Limit: Strength and Damping must not be negative", at);
            made.active = false; // until it is first driven
            rig.joints.push_back(std::move(made));
            lua_settop(state, joints);
        }
        Muscles made{&simulation, {}};
        try {
            made.handle = simulation.addMuscles(std::move(rig), parts, motors);
        } catch (const std::invalid_argument &error) {
            luaL_error(state, "%s", error.what());
        }
        *static_cast<Muscles *>(lua_newuserdatataggedwithmetatable(state, sizeof(Muscles), MusclesUserdata)) = made;
        return 1;
    }
}
