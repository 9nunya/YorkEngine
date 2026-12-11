#include "engine/scripting/detail/instance_bridge.hxx"
#include "engine/scripting/detail/animation_bridge.hxx"
#include "engine/scripting/detail/audio_bridge.hxx"
#include "engine/scripting/detail/constraint_bridge.hxx"
#include "engine/scripting/detail/value_bridge.hxx"
#include "engine/scripting/detail/run_service_bridge.hxx"
#include "engine/scripting/detail/ui_bridge.hxx"

#include <cmath>
#include <cstdint>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "engine/animation/animator_instance.hxx"
#include "engine/animation/motion_matcher_instance.hxx"
#include "engine/audio/sound_instance.hxx"
#include "engine/core/model_instance.hxx"
#include "engine/reflection/reflection.hxx"
#include "engine/render/vignette_instance.hxx"
#include "engine/core/world/world.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/physics/instances/attachment.hxx"
#include "engine/physics/instances/constraints/ball_socket_constraint.hxx"
#include "engine/physics/instances/constraints/hinge_constraint.hxx"
#include "engine/physics/instances/constraints/motor_constraint.hxx"
#include "engine/physics/instances/constraints/prismatic_constraint.hxx"
#include "engine/physics/instances/constraints/spring_constraint.hxx"
#include "engine/physics/instances/constraints/weld_constraint.hxx"
#include "engine/render/camera_instance.hxx"
#include "engine/render/landscape_instances.hxx"
#include "engine/render/material_library.hxx"
#include "engine/fluid/fluid_instance.hxx"
#include "engine/render/light_instance.hxx"
#include "engine/render/part_instance.hxx"
#include "lua.h"
#include "lualib.h"

namespace york::engine {
    namespace {
        constexpr const char *instanceMetatable = "York.Instance";

        // What an Instance is, worked out once when its handle is made, so a
        // property access does not run a chain of dynamic_casts (each one a
        // type-name comparison on some ABIs) every time a script touches it.
        enum class Family : std::uint8_t { Part, Vignette, Ui, Constraint, Other };

        struct Handle {
            Instance *instance{};
            Family family{Family::Other};
            Event<Instance *>::Connection destroying;
            ~Handle() { destroying.disconnect(); }
        };

        Family classify(Instance &instance) {
            switch (instance.instanceType()) {
                case InstanceType::BasePart:
                case InstanceType::Part:
                case InstanceType::MeshPart:
                    return Family::Part;
                case InstanceType::Nothing:
                    break;
                default:
                    // Cameras, lights, sounds, the World, services: never UI or a vignette.
                    return Family::Other;
            }
            if (dynamic_cast<VignetteInstance *>(&instance)) return Family::Vignette;
            if (dynamic_cast<Constraint *>(&instance)) return Family::Constraint;
            if (dynamic_cast<Attachment *>(&instance)) return Family::Other;
            // Everything else untagged may be a UI object; the UI bridge decides.
            return Family::Ui;
        }

        struct Userdata {
            std::shared_ptr<Handle> handle;
        };

        // The Instance behind a script value, or null (not an Instance, or already destroyed).
        static Instance *instanceFromScript(lua_State *state, int index) {
            void *value = lua_touserdatatagged(state, index, scripting::detail::InstanceUserdata);
            if (!value) return nullptr;
            const auto *data = static_cast<Userdata *>(value);
            return data->handle ? data->handle->instance : nullptr;
        }

        static Userdata *checkUserdata(lua_State *state, int index) {
            void *value = lua_touserdatatagged(state, index, scripting::detail::InstanceUserdata);
            if (!value) luaL_typeerrorL(state, index, instanceMetatable);
            return static_cast<Userdata *>(value);
        }

        Handle &requireHandle(lua_State *state, int index) {
            auto *value = checkUserdata(state, index);
            Handle &handle = *value->handle;
            if (!handle.instance || handle.instance->isDestroying() || handle.instance->isDestroyed())
                luaL_error(state, "Instance has been destroyed");
            return handle;
        }

        Instance *requireInstance(lua_State *state, int index) {
            auto *value = checkUserdata(state, index);
            Instance *instance = value->handle->instance;
            // A prior native Destroying listener may run before our handle's
            // invalidation callback. Never expose an object in that interval.
            if (!instance || instance->isDestroying() || instance->isDestroyed())
                luaL_error(state, "Instance has been destroyed");
            return instance;
        }

        glm::vec3 checkVector(lua_State *state, int index) {
            const LUA_VECTOR_TYPE *value = luaL_checkvector(state, index);
            const glm::vec3 result{value[0], value[1], value[2]};
            if (!std::isfinite(result.x) || !std::isfinite(result.y) || !std::isfinite(result.z))
                luaL_error(state, "Vector3 must be finite");
            return result;
        }

        void pushVector(lua_State *state, glm::vec3 value) {
            lua_pushvector(state, value.x, value.y, value.z);
        }

        int vectorNew(lua_State *state) {
            const glm::vec3 value{static_cast<float>(luaL_checknumber(state, 1)),
                                  static_cast<float>(luaL_checknumber(state, 2)),
                                  static_cast<float>(luaL_checknumber(state, 3))};
            if (!std::isfinite(value.x) || !std::isfinite(value.y) || !std::isfinite(value.z))
                luaL_error(state, "Vector3 must be finite");
            pushVector(state, value);
            return 1;
        }

        const char *shapeName(const Part::Shape shape) {
            switch (shape) {
            case Part::Shape::Box: return "Box";
            case Part::Shape::Cylinder: return "Cylinder";
            case Part::Shape::Ball: return "Ball";
            case Part::Shape::Capsule: return "Capsule";
            }
            return "Box";
        }

        Part::Shape checkShape(lua_State *state, const int index) {
            const std::string_view name{luaL_checkstring(state, index)};
            if (name == "Box") return Part::Shape::Box;
            if (name == "Cylinder") return Part::Shape::Cylinder;
            if (name == "Ball") return Part::Shape::Ball;
            if (name == "Capsule") return Part::Shape::Capsule;
            luaL_error(state, "unknown Part shape");
            return Part::Shape::Box;
        }
    }

    Instance &scripting::detail::checkInstance(lua_State *state, int index) {
        return *requireInstance(state, index);
    }

    class InstanceBridge::Impl {
    public:
        std::function<std::string(lua_State *, Instance &)> writeGuard;
        std::function<void(lua_State *, Instance &)> createHook;
        Impl(World &world, physics::Simulation *simulation, RunServiceBridge *signals)
            : world{world}, simulation{simulation}, signals{signals} {}

        std::shared_ptr<Handle> handleFor(Instance &instance) {
            const auto found = handles.find(&instance);
            if (found != handles.end()) {
                if (auto existing = found->second.lock(); existing && existing->instance == &instance)
                    return existing;
                handles.erase(found);
            }
            auto result = std::make_shared<Handle>();
            result->instance = &instance;
            result->family = classify(instance);
            std::weak_ptr<Handle> weak = result;
            result->destroying = instance.Destroying.connect([weak](Instance *) {
                if (auto handle = weak.lock()) handle->instance = nullptr;
            });
            handles.emplace(&instance, result);
            return result;
        }

        void push(lua_State *state, Instance *instance) {
            if (!instance) {
                lua_pushnil(state);
                return;
            }
            auto handle = handleFor(*instance);
            // Tagged: the destructor and metatable belong to the tag (install).
            new (lua_newuserdatataggedwithmetatable(state, sizeof(Userdata), scripting::detail::InstanceUserdata))
                Userdata{std::move(handle)};
        }

        static Impl &from(lua_State *state) {
            return *static_cast<Impl *>(lua_touserdata(state, lua_upvalueindex(1)));
        }

        void pushMethod(lua_State *state, lua_CFunction function, const char *name) {
            lua_pushlightuserdata(state, this);
            lua_pushcclosure(state, function, name, 1);
        }

        static int create(lua_State *state) {
            Impl &bridge = from(state);
            const std::string_view type{luaL_checkstring(state, 1)};
            std::unique_ptr<Instance> instance;
            if (type == "Instance") instance = std::make_unique<Instance>();
            else if (type == "Part") instance = std::make_unique<Part>();
            else if (type == "Attachment") instance = std::make_unique<Attachment>();
            else if (type == "WeldConstraint") instance = std::make_unique<WeldConstraint>();
            else if (type == "BallSocketConstraint") instance = std::make_unique<BallSocketConstraint>();
            else if (type == "HingeConstraint") instance = std::make_unique<HingeConstraint>();
            else if (type == "SpringConstraint") instance = std::make_unique<SpringConstraint>();
            else if (type == "MotorConstraint") instance = std::make_unique<MotorConstraint>();
            else if (type == "PrismaticConstraint") instance = std::make_unique<PrismaticConstraint>();
            else if (type == "Sound") instance = std::make_unique<SoundInstance>();
            else if (type == "Vignette") instance = std::make_unique<VignetteInstance>();
            else if (type == "Animator") instance = std::make_unique<AnimatorInstance>();
            else if (type == "MotionMatcher") instance = std::make_unique<MotionMatcherInstance>();
            else if (type == "Model") instance = std::make_unique<ModelInstance>();
            else if (type == "Folder") instance = std::make_unique<Instance>(std::vector<ClassAttribute>{}, InstanceType::Nothing, "Folder");
            else if (type == "Light") {
                // Projects need a visible default scene without a scene asset.
                // Directional light values are deliberately neutral and can be
                // adjusted later through the Inspector once light properties
                // are exposed to scripting.
                const types::Light light{
                    .type = types::LightType::Directional,
                    .directionToLight = glm::normalize(glm::vec3{0.4f, 1.0f, 0.5f}),
                    .intensity = 2.0f,
                    .castsShadows = true,
                    .shadowRadius = 18.0f,
                    .distance = 45.0f,
                };
                instance = std::make_unique<LightInstance>(light);
            } else if (!(instance = scripting::detail::createUiInstance(type))) {
                // Every other creatable class the reflection registry knows
                // (Sky, Atmosphere, Clouds, ...).
                instance = reflection::Registry::instance().create(type);
                if (!instance)
                    luaL_error(state, "unknown Instance class");
            }
            Instance *raw = instance.get();
            if (bridge.createHook) bridge.createHook(state, *raw);
            bridge.detached.emplace(raw, std::move(instance));
            bridge.push(state, raw);
            return 1;
        }

        // ---- Pivots (Models, and any positional Instance) -----------------

        static ModelInstance &requireModel(lua_State *state) {
            auto *model = dynamic_cast<ModelInstance *>(requireInstance(state, 1));
            if (!model) luaL_error(state, "method does not apply to this Instance");
            return *model;
        }

        static PFrame parentFrameOf(const Instance &instance) {
            for (Instance *ancestor = instance.parent(); ancestor != nullptr; ancestor = ancestor->parent())
                if (const auto *positional = PositionalInstance::cast(ancestor))
                    return positional->worldPFrame();
            return {};
        }

        static int getPivot(lua_State *state) {
            Instance *instance = requireInstance(state, 1);
            if (auto *model = dynamic_cast<ModelInstance *>(instance))
                scripting::detail::pushPFrame(state, model->pivot());
            else if (auto *positional = PositionalInstance::cast(instance))
                scripting::detail::pushPFrame(state, positional->worldPFrame());
            else
                luaL_error(state, "Instance has no pivot");
            return 1;
        }

        static int pivotTo(lua_State *state) {
            Instance *instance = requireInstance(state, 1);
            const PFrame target = scripting::detail::checkPFrame(state, 2);
            try {
                if (auto *model = dynamic_cast<ModelInstance *>(instance))
                    model->pivotTo(target);
                else if (auto *positional = PositionalInstance::cast(instance))
                    positional->setLocalPFrame(compose(parentFrameOf(*positional).inverse(), target));
                else
                    luaL_error(state, "Instance has no pivot");
            } catch (const std::invalid_argument &error) {
                luaL_error(state, "%s", error.what());
            }
            return 0;
        }

        static int modelMoveTo(lua_State *state) {
            ModelInstance &model = requireModel(state);
            const glm::vec3 position = checkVector(state, 2);
            try { model.moveTo(position); }
            catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
            return 0;
        }

        static int modelTranslateBy(lua_State *state) {
            ModelInstance &model = requireModel(state);
            const glm::vec3 offset = checkVector(state, 2);
            try { model.translateBy(offset); }
            catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
            return 0;
        }

        static int modelBoundingBox(lua_State *state) {
            const ModelInstance::BoundingBox box = requireModel(state).boundingBox();
            scripting::detail::pushPFrame(state, box.frame);
            pushVector(state, box.size);
            return 2;
        }

        static int modelExtentsSize(lua_State *state) {
            pushVector(state, requireModel(state).extentsSize());
            return 1;
        }

        static float checkFinite(lua_State *state, const int index) {
            const double value = luaL_checknumber(state, index);
            if (!std::isfinite(value))
                luaL_argerror(state, index, "number must be finite");
            return static_cast<float>(value);
        }

        static int terrainGetHeight(lua_State *state) {
            auto *terrain = dynamic_cast<TerrainInstance *>(requireInstance(state, 1));
            if (!terrain) luaL_error(state, "method does not apply to this Instance");
            lua_pushnumber(state, terrain->heightAt(checkFinite(state, 2), checkFinite(state, 3)));
            return 1;
        }

        static int terrainGetNormal(lua_State *state) {
            auto *terrain = dynamic_cast<TerrainInstance *>(requireInstance(state, 1));
            if (!terrain) luaL_error(state, "method does not apply to this Instance");
            pushVector(state, terrain->normalAt(checkFinite(state, 2), checkFinite(state, 3)));
            return 1;
        }

        // { {Position, Radius, Scale, Yaw, Variant}, ... }: trees near a point.
        static int forestGetTreesNear(lua_State *state) {
            auto *forest = dynamic_cast<ForestInstance *>(requireInstance(state, 1));
            if (!forest) luaL_error(state, "method does not apply to this Instance");
            const glm::vec3 position = checkVector(state, 2);
            const float radius = checkFinite(state, 3);
            if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z))
                luaL_argerror(state, 2, "position must be finite");
            if (radius < 0.0f || radius > 1.0e5f)
                luaL_argerror(state, 3, "radius must be between 0 and 100000");
            const std::vector<ForestInstance::Tree> trees = forest->treesNear(position, radius);
            lua_createtable(state, static_cast<int>(trees.size()), 0);
            int index = 1;
            for (const ForestInstance::Tree &tree : trees) {
                lua_createtable(state, 0, 5);
                pushVector(state, tree.position);
                lua_setfield(state, -2, "Position");
                lua_pushnumber(state, ForestInstance::kTrunkRadius * tree.scale);
                lua_setfield(state, -2, "Radius");
                lua_pushnumber(state, tree.scale);
                lua_setfield(state, -2, "Scale");
                lua_pushnumber(state, tree.yaw);
                lua_setfield(state, -2, "Yaw");
                lua_pushnumber(state, static_cast<lua_Number>(tree.variant));
                lua_setfield(state, -2, "Variant");
                lua_rawseti(state, -2, index++);
            }
            return 1;
        }

        // Forest:PlaceTree(position, scale?, yaw?, variant?)
        static int forestPlaceTree(lua_State *state) {
            auto *forest = dynamic_cast<ForestInstance *>(requireInstance(state, 1));
            if (!forest) luaL_error(state, "method does not apply to this Instance");
            const glm::vec3 position = checkVector(state, 2);
            const float scale = lua_isnoneornil(state, 3) ? 1.0f : checkFinite(state, 3);
            const float yaw = lua_isnoneornil(state, 4) ? 0.0f : checkFinite(state, 4);
            const double variant = lua_isnoneornil(state, 5) ? 0.0 : luaL_checknumber(state, 5);
            if (!(variant >= 0.0 && variant < 4294967296.0) || std::floor(variant) != variant)
                luaL_argerror(state, 5, "variant must be a whole number from 0");
            try {
                forest->placeTree({position.x, position.z}, scale, yaw, static_cast<uint32_t>(variant));
            } catch (const std::invalid_argument &error) {
                luaL_error(state, "%s", error.what());
            }
            return 0;
        }

        static int forestClearPlacedTrees(lua_State *state) {
            auto *forest = dynamic_cast<ForestInstance *>(requireInstance(state, 1));
            if (!forest) luaL_error(state, "method does not apply to this Instance");
            forest->clearPlacedTrees();
            return 0;
        }

        static int grassInteract(lua_State *state) {
            auto *grass = dynamic_cast<GrassInstance *>(requireInstance(state, 1));
            if (!grass) luaL_error(state, "method does not apply to this Instance");
            const glm::vec3 position = checkVector(state, 2);
            const float radius = checkFinite(state, 3);
            const float pressure = checkFinite(state, 4);
            const bool blood = lua_toboolean(state, 5);
            try {
                grass->addInteraction(position, radius, pressure, blood);
            } catch (const std::invalid_argument &error) {
                luaL_error(state, "%s", error.what());
            }
            return 0;
        }

        static int grassStain(lua_State *state) {
            auto *grass = dynamic_cast<GrassInstance *>(requireInstance(state, 1));
            if (!grass) luaL_error(state, "method does not apply to this Instance");
            const glm::vec3 position = checkVector(state, 2);
            const float radius = checkFinite(state, 3);
            const float amount = checkFinite(state, 4);
            try {
                grass->addStain(position, radius, amount);
            } catch (const std::invalid_argument &error) {
                luaL_error(state, "%s", error.what());
            }
            return 0;
        }

        static int grassClearStains(lua_State *state) {
            auto *grass = dynamic_cast<GrassInstance *>(requireInstance(state, 1));
            if (!grass) luaL_error(state, "method does not apply to this Instance");
            grass->clearStains();
            return 0;
        }

        static int grassClearInteractions(lua_State *state) {
            auto *grass = dynamic_cast<GrassInstance *>(requireInstance(state, 1));
            if (!grass) luaL_error(state, "method does not apply to this Instance");
            grass->clearInteractions();
            return 0;
        }

        // ---- Fluids --------------------------------------------------------

        static FluidInstance &requireFluid(lua_State *state) {
            auto *fluid = dynamic_cast<FluidInstance *>(requireInstance(state, 1));
            if (!fluid) luaL_error(state, "method does not apply to this Instance");
            return *fluid;
        }

        // fluid:Emit(position, velocity, count, spread?, velocitySpread?) -> added
        static int fluidEmit(lua_State *state) {
            FluidInstance &fluid = requireFluid(state);
            const glm::vec3 position = checkVector(state, 2);
            const glm::vec3 velocity = checkVector(state, 3);
            const double count = checkFinite(state, 4);
            const float spread = lua_isnoneornil(state, 5) ? 0.0f : checkFinite(state, 5);
            const float velocitySpread = lua_isnoneornil(state, 6) ? 0.0f : checkFinite(state, 6);
            if (count < 0 || count > 100000) luaL_error(state, "Emit count out of range");
            std::size_t added = 0;
            try {
                added = fluid.emit(position, velocity, static_cast<int>(count), spread, velocitySpread);
            } catch (const std::invalid_argument &error) {
                luaL_error(state, "%s", error.what());
            }
            lua_pushnumber(state, static_cast<double>(added));
            return 1;
        }

        // fluid:EmitBox(minimum, maximum, velocity?) -> added
        static int fluidEmitBox(lua_State *state) {
            FluidInstance &fluid = requireFluid(state);
            const glm::vec3 minimum = checkVector(state, 2);
            const glm::vec3 maximum = checkVector(state, 3);
            const glm::vec3 velocity = lua_isnoneornil(state, 4) ? glm::vec3{0.0f} : checkVector(state, 4);
            lua_pushnumber(state, static_cast<double>(fluid.emitBox(minimum, maximum, velocity)));
            return 1;
        }

        static int fluidClear(lua_State *state) {
            requireFluid(state).clear();
            return 0;
        }

        static int fluidGetParticleCount(lua_State *state) {
            lua_pushnumber(state, static_cast<double>(requireFluid(state).particleCount()));
            return 1;
        }

        // fluid:TakeImpacts() -> { { Position, Normal, Velocity, Speed, Part? } },
        // oldest first. Part is the body it landed on while that still exists.
        static int fluidTakeImpacts(lua_State *state) {
            Impl &bridge = from(state);
            const std::vector<fluid::Impact> impacts = requireFluid(state).takeImpacts();
            lua_createtable(state, static_cast<int>(impacts.size()), 0);
            int index = 1;
            for (const fluid::Impact &impact : impacts) {
                lua_createtable(state, 0, 5);
                if (impact.body != 0 && bridge.simulation) {
                    if (PhysicalInstance *part = bridge.simulation->instance(physics::BodyHandle{impact.body});
                        part != nullptr && !part->isDestroyed()) {
                        bridge.push(state, part);
                        lua_setfield(state, -2, "Part");
                    }
                }
                pushVector(state, impact.position);
                lua_setfield(state, -2, "Position");
                pushVector(state, impact.normal);
                lua_setfield(state, -2, "Normal");
                pushVector(state, impact.velocity);
                lua_setfield(state, -2, "Velocity");
                lua_pushnumber(state, impact.speed);
                lua_setfield(state, -2, "Speed");
                lua_rawseti(state, -2, index++);
            }
            return 1;
        }

        // fluid:EmitArea(minimum, maximum, velocity, count, velocitySpread?) -> added
        static int fluidEmitArea(lua_State *state) {
            FluidInstance &fluid = requireFluid(state);
            const glm::vec3 minimum = checkVector(state, 2);
            const glm::vec3 maximum = checkVector(state, 3);
            const glm::vec3 velocity = checkVector(state, 4);
            const double count = checkFinite(state, 5);
            const float velocitySpread = lua_isnoneornil(state, 6) ? 0.0f : checkFinite(state, 6);
            if (count < 0 || count > 100000) luaL_error(state, "EmitArea count out of range");
            std::size_t added = 0;
            try {
                added = fluid.emitArea(minimum, maximum, velocity, static_cast<int>(count), velocitySpread);
            } catch (const std::invalid_argument &error) {
                luaL_error(state, "%s", error.what());
            }
            lua_pushnumber(state, static_cast<double>(added));
            return 1;
        }

        // fluid:Stain(position, normal, volume?, velocity?): liquid laid on a
        // surface by hand (volume m^3; default one particle's worth).
        static int fluidStain(lua_State *state) {
            FluidInstance &fluid = requireFluid(state);
            const glm::vec3 position = checkVector(state, 2);
            const glm::vec3 normal = checkVector(state, 3);
            const float volume = lua_isnoneornil(state, 4) ? 0.0f : checkFinite(state, 4);
            const glm::vec3 velocity = lua_isnoneornil(state, 5) ? glm::vec3{0.0f} : checkVector(state, 5);
            try {
                fluid.stain(position, normal, volume, velocity);
            } catch (const std::invalid_argument &error) {
                luaL_error(state, "%s", error.what());
            }
            return 0;
        }

        static int fluidClearStains(lua_State *state) {
            requireFluid(state).clearStains();
            return 0;
        }

        static int fluidGetStainCount(lua_State *state) {
            lua_pushnumber(state, static_cast<double>(requireFluid(state).stains().size()));
            return 1;
        }

        // fluid:ApplyPreset(name) -> bool: "Blood", "Water", "Oil", "Mud", "Rain".
        static int fluidApplyPreset(lua_State *state) {
            FluidInstance &fluid = requireFluid(state);
            const char *name = luaL_checkstring(state, 2);
            lua_pushboolean(state, fluid.applyPreset(name) ? 1 : 0);
            return 1;
        }

        // fluid:GetParticles(max?) -> { Vector3 }: where the liquid is (a
        // consumer's own sampling, e.g. what is pooled on a face).
        static int fluidGetParticles(lua_State *state) {
            const FluidInstance &fluid = requireFluid(state);
            const auto positions = fluid.solver().positions();
            std::size_t limit = positions.size();
            if (!lua_isnoneornil(state, 2)) limit = std::min(limit, static_cast<std::size_t>(std::max(0.0f, std::floor(checkFinite(state, 2)))));
            lua_createtable(state, static_cast<int>(limit), 0);
            for (std::size_t i = 0; i < limit; ++i) {
                pushVector(state, positions[i]);
                lua_rawseti(state, -2, static_cast<int>(i + 1));
            }
            return 1;
        }

        bool indexModel(lua_State *state, Instance &instance, const std::string_view key) {
            if (dynamic_cast<TerrainInstance *>(&instance) != nullptr) {
                if (key == "GetHeight") { pushMethod(state, terrainGetHeight, "GetHeight"); return true; }
                if (key == "GetNormal") { pushMethod(state, terrainGetNormal, "GetNormal"); return true; }
            } else if (dynamic_cast<ForestInstance *>(&instance) != nullptr) {
                if (key == "GetTreesNear") { pushMethod(state, forestGetTreesNear, "GetTreesNear"); return true; }
                if (key == "PlaceTree") { pushMethod(state, forestPlaceTree, "PlaceTree"); return true; }
                if (key == "ClearPlacedTrees") { pushMethod(state, forestClearPlacedTrees, "ClearPlacedTrees"); return true; }
            } else if (dynamic_cast<FluidInstance *>(&instance) != nullptr) {
                if (key == "Emit") { pushMethod(state, fluidEmit, "Emit"); return true; }
                if (key == "EmitBox") { pushMethod(state, fluidEmitBox, "EmitBox"); return true; }
                if (key == "Clear") { pushMethod(state, fluidClear, "Clear"); return true; }
                if (key == "GetParticleCount") { pushMethod(state, fluidGetParticleCount, "GetParticleCount"); return true; }
                if (key == "TakeImpacts") { pushMethod(state, fluidTakeImpacts, "TakeImpacts"); return true; }
                if (key == "GetParticles") { pushMethod(state, fluidGetParticles, "GetParticles"); return true; }
                if (key == "EmitArea") { pushMethod(state, fluidEmitArea, "EmitArea"); return true; }
                if (key == "Stain") { pushMethod(state, fluidStain, "Stain"); return true; }
                if (key == "ClearStains") { pushMethod(state, fluidClearStains, "ClearStains"); return true; }
                if (key == "GetStainCount") { pushMethod(state, fluidGetStainCount, "GetStainCount"); return true; }
                if (key == "ApplyPreset") { pushMethod(state, fluidApplyPreset, "ApplyPreset"); return true; }
            } else if (dynamic_cast<GrassInstance *>(&instance) != nullptr) {
                if (key == "Interact") { pushMethod(state, grassInteract, "Interact"); return true; }
                if (key == "ClearInteractions") { pushMethod(state, grassClearInteractions, "ClearInteractions"); return true; }
                if (key == "Stain") { pushMethod(state, grassStain, "Stain"); return true; }
                if (key == "ClearStains") { pushMethod(state, grassClearStains, "ClearStains"); return true; }
            }
            if (key == "GetPivot") pushMethod(state, getPivot, "GetPivot");
            else if (key == "PivotTo") pushMethod(state, pivotTo, "PivotTo");
            else {
                auto *model = dynamic_cast<ModelInstance *>(&instance);
                if (model == nullptr)
                    return false;
                if (key == "PrimaryPart") push(state, model->primaryPart());
                else if (key == "WorldPivot") scripting::detail::pushPFrame(state, model->worldPivot());
                else if (key == "MoveTo") pushMethod(state, modelMoveTo, "MoveTo");
                else if (key == "TranslateBy") pushMethod(state, modelTranslateBy, "TranslateBy");
                else if (key == "GetBoundingBox") pushMethod(state, modelBoundingBox, "GetBoundingBox");
                else if (key == "GetExtentsSize") pushMethod(state, modelExtentsSize, "GetExtentsSize");
                else return false;
            }
            return true;
        }

        // ---- Reflection fallback: any registered property, by its type ----

        [[nodiscard]] reflection::PropertyContext propertyContext() const {
            reflection::PropertyContext context = assets;
            context.simulation = simulation;
            return context;
        }

        bool pushRegistryProperty(lua_State *state, Instance &instance, const std::string_view key) {
            const reflection::PropertyInfo *info = reflection::Registry::instance().property(instance, key);
            if (info == nullptr || !info->get)
                return false;
            const std::optional<reflection::PropertyValue> value = info->get(instance, propertyContext());
            if (!value) {
                lua_pushnil(state);
                return true;
            }
            using reflection::PropertyType;
            switch (info->type) {
                case PropertyType::Bool: lua_pushboolean(state, std::get<bool>(*value) ? 1 : 0); break;
                case PropertyType::Number:
                case PropertyType::Angle: lua_pushnumber(state, std::get<double>(*value)); break;
                case PropertyType::String:
                case PropertyType::Enum: {
                    const std::string &text = std::get<std::string>(*value);
                    lua_pushlstring(state, text.data(), text.size());
                    break;
                }
                case PropertyType::Vector3: pushVector(state, std::get<glm::vec3>(*value)); break;
                case PropertyType::Color: scripting::detail::pushColor(state, std::get<glm::vec3>(*value)); break;
                case PropertyType::Rotation: scripting::detail::pushRotation(state, std::get<glm::quat>(*value)); break;
                case PropertyType::InstanceRef: push(state, std::get<Instance *>(*value)); break;
                default: return false; // UI value types have their own bridge.
            }
            return true;
        }

        bool setRegistryProperty(lua_State *state, Instance &instance, const std::string_view key, const int index) {
            const reflection::PropertyInfo *info = reflection::Registry::instance().property(instance, key);
            if (info == nullptr)
                return false;
            if (info->readOnly())
                luaL_error(state, "%s is read-only", std::string{key}.c_str());
            using reflection::PropertyType;
            reflection::PropertyValue value;
            switch (info->type) {
                case PropertyType::Bool: value = luaL_checkboolean(state, index) != 0; break;
                case PropertyType::Number:
                case PropertyType::Angle: value = luaL_checknumber(state, index); break;
                case PropertyType::String:
                case PropertyType::Enum: value = std::string{luaL_checkstring(state, index)}; break;
                case PropertyType::Vector3: value = checkVector(state, index); break;
                case PropertyType::Color: value = scripting::detail::checkColor(state, index); break;
                case PropertyType::Rotation: value = scripting::detail::checkQuaternion(state, index); break;
                case PropertyType::InstanceRef:
                    value = lua_isnil(state, index) ? static_cast<Instance *>(nullptr) : requireInstance(state, index);
                    break;
                default: return false;
            }
            try {
                info->set(instance, value, propertyContext());
            } catch (const std::exception &error) {
                luaL_error(state, "%s", error.what());
            }
            return true;
        }

        static int destroy(lua_State *state) {
            Impl &bridge = from(state);
            Instance *instance = requireInstance(state, 1);
            if (instance == &bridge.world) luaL_error(state, "cannot destroy World");
            if (bridge.writeGuard)
                if (const std::string why = bridge.writeGuard(state, *instance); !why.empty()) luaL_error(state, "%s", why.c_str());
            const bool owned = bridge.detached.contains(instance);
            instance->destroy();
            if (owned) bridge.detached.erase(instance);
            return 0;
        }

        static int applyLoad(lua_State *state, bool impulse) {
            Impl &bridge = from(state);
            auto *physical = dynamic_cast<PhysicalInstance *>(requireInstance(state, 1));
            if (!physical || !bridge.simulation) luaL_error(state, "physics simulation is unavailable");
            const glm::vec3 load = checkVector(state, 2);
            const glm::vec3 point = lua_isnoneornil(state, 3) ? physical->worldPosition() : checkVector(state, 3);
            const auto handle = bridge.simulation->bodyFor(*physical);
            if (!handle) luaL_error(state, "Instance is not in the simulation World");
            try {
                if (impulse) bridge.simulation->applyImpulse(*handle, load, point);
                else bridge.simulation->applyForce(*handle, load, point);
            } catch (const std::invalid_argument &error) {
                luaL_error(state, "%s", error.what());
            }
            return 0;
        }

        static int applyImpulse(lua_State *state) { return applyLoad(state, true); }
        static int applyForce(lua_State *state) { return applyLoad(state, false); }

        // Kinematic bodies: move to a world PFrame by the next physics step, with
        // the velocity that motion implies (so contacts feel it). Assigning PFrame
        // instead teleports the body with no velocity.
        static int moveKinematic(lua_State *state) {
            Impl &bridge = from(state);
            auto *physical = dynamic_cast<PhysicalInstance *>(requireInstance(state, 1));
            if (!physical || !bridge.simulation) luaL_error(state, "physics simulation is unavailable");
            const PFrame target = scripting::detail::checkPFrame(state, 2);
            const auto handle = bridge.simulation->bodyFor(*physical);
            if (!handle) luaL_error(state, "Instance is not in the simulation World");
            try {
                bridge.simulation->setKinematicTarget(*handle, target);
            } catch (const std::invalid_argument &error) {
                luaL_error(state, "%s", error.what());
            }
            return 0;
        }

        static int setMass(lua_State *state) {
            auto *physical = dynamic_cast<PhysicalInstance *>(requireInstance(state, 1));
            if (!physical) luaL_error(state, "Instance has no mass");
            const float mass = static_cast<float>(luaL_checknumber(state, 2));
            try { physical->setMass(mass); }
            catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
            return 0;
        }

        static int setDamping(lua_State *state) {
            auto *physical = dynamic_cast<PhysicalInstance *>(requireInstance(state, 1));
            if (!physical) luaL_error(state, "Instance has no damping");
            const float linear = static_cast<float>(luaL_checknumber(state, 2));
            const float angular = static_cast<float>(luaL_checknumber(state, 3));
            try { physical->setDamping(linear, angular); }
            catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
            return 0;
        }

        static int setContinuousCollision(lua_State *state) {
            auto *physical = dynamic_cast<PhysicalInstance *>(requireInstance(state, 1));
            if (!physical) luaL_error(state, "Instance has no continuous collision setting");
            const bool enabled = luaL_checkboolean(state, 2);
            try { physical->setContinuousCollision(enabled); }
            catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
            return 0;
        }

        static int descendants(lua_State *state) {
            Impl &bridge = from(state);
            const auto list = requireInstance(state, 1)->descendants();
            lua_createtable(state, static_cast<int>(list.size()), 0);
            for (std::size_t i = 0; i < list.size(); ++i) {
                bridge.push(state, list[i]);
                lua_rawseti(state, -2, static_cast<int>(i + 1));
            }
            return 1;
        }

        static int findFirstChild(lua_State *state) {
            Impl &bridge = from(state);
            Instance *instance = requireInstance(state, 1);
            size_t length = 0;
            const char *name = luaL_checklstring(state, 2, &length);
            for (Instance *child : instance->children()) {
                if (child->name() == std::string_view{name, length}) {
                    bridge.push(state, child);
                    return 1;
                }
            }
            lua_pushnil(state);
            return 1;
        }

        static int isDescendantOf(lua_State *state) {
            Instance *instance = requireInstance(state, 1);
            Instance *ancestor = requireInstance(state, 2);
            for (Instance *parent = instance->parent(); parent; parent = parent->parent()) {
                if (parent == ancestor) {
                    lua_pushboolean(state, true);
                    return 1;
                }
            }
            lua_pushboolean(state, false);
            return 1;
        }

        physics::RigidBody *bodyOfPart(BasePart &part) {
            if (!simulation) return nullptr;
            const auto handle = simulation->bodyFor(part);
            return handle ? const_cast<physics::RigidBody *>(simulation->body(*handle)) : nullptr;
        }

        // The properties scripts read from bodies every tick, without a cast.
        bool indexPart(lua_State *state, BasePart &part, const std::string_view key) {
            if (key == "Position") {
                pushVector(state, part.localPFrame().position);
            } else if (key == "Velocity" || key == "AngularVelocity") {
                physics::RigidBody *body = bodyOfPart(part);
                if (!body) luaL_error(state, "Instance is not in the simulation World");
                pushVector(state, key == "Velocity" ? body->linearVelocity : body->angularVelocity);
            } else if (key == "PFrame") {
                scripting::detail::pushPFrame(state, part.localPFrame());
            } else if (key == "WorldPFrame") {
                scripting::detail::pushPFrame(state, part.worldPFrame());
            } else if (key == "Name") {
                lua_pushlstring(state, part.name().data(), part.name().size());
            } else if (key == "Size") {
                pushVector(state, part.size());
            } else if (key == "Color") {
                scripting::detail::pushColor(state, part.color());
            } else if (key == "ApplyImpulse") {
                pushMethod(state, applyImpulse, "ApplyImpulse");
            } else {
                return false;
            }
            return true;
        }

        physics::RigidBody *bodyOf(Instance &instance) {
            auto *physical = dynamic_cast<PhysicalInstance *>(&instance);
            if (!physical || !simulation) return nullptr;
            const auto handle = simulation->bodyFor(*physical);
            return handle ? const_cast<physics::RigidBody *>(simulation->body(*handle)) : nullptr;
        }

        Instance *instanceForBody(const physics::BodyHandle handle) const {
            if (!simulation) return nullptr;
            return simulation->instance(handle);
        }

        static int raycast(lua_State *state) {
            Impl &bridge = from(state);
            requireInstance(state, 1);
            if (!bridge.simulation) luaL_error(state, "physics simulation is unavailable");
            const glm::vec3 origin = checkVector(state, 2);
            const glm::vec3 direction = checkVector(state, 3);
            const float distance = static_cast<float>(luaL_checknumber(state, 4));
            if (glm::length(direction) <= 1e-6f) luaL_error(state, "ray direction must be nonzero");
            if (!std::isfinite(distance) || distance <= 0.0f)
                luaL_error(state, "ray distance must be finite and positive");
            physics::QueryFilter filter{.includeSensors = false};
            // The colon receiver occupies argument 1, so the optional ignored
            // Instance is argument 5 (after origin, direction, and distance).
            if (lua_type(state, 5) == LUA_TNUMBER) {
                // A CollisionGroup: skip every part in it (one figure's body).
                const double group = lua_tonumber(state, 5);
                if (!(group >= 0.0 && group <= 4294967295.0) || group != std::floor(group))
                    luaL_error(state, "ignored CollisionGroup must be a whole non-negative number");
                filter.ignoreGroup = static_cast<std::uint32_t>(group);
            } else if (!lua_isnoneornil(state, 5)) {
                auto *ignored = dynamic_cast<PhysicalInstance *>(requireInstance(state, 5));
                if (ignored) {
                    const auto handle = bridge.simulation->bodyFor(*ignored);
                    if (handle) filter.ignore = *handle;
                }
            }
            const auto hit = bridge.simulation->rayCast(origin, glm::normalize(direction), distance, filter);
            if (!hit) {
                lua_pushnil(state);
                return 1;
            }
            lua_createtable(state, 0, 4);
            pushVector(state, hit->point);
            lua_setfield(state, -2, "Position");
            pushVector(state, hit->normal);
            lua_setfield(state, -2, "Normal");
            lua_pushnumber(state, hit->distance);
            lua_setfield(state, -2, "Distance");
            bridge.push(state, bridge.instanceForBody(hit->body));
            lua_setfield(state, -2, "Instance");
            return 1;
        }

        // World:GetContacts(minimumImpulse?) -> { {A, B, Position, Normal, Impulse} }
        // for every body pair the solver held apart during the last fixed tick.
        static int contacts(lua_State *state) {
            Impl &bridge = from(state);
            requireInstance(state, 1);
            if (!bridge.simulation) luaL_error(state, "physics simulation is unavailable");
            const float minimum = static_cast<float>(luaL_optnumber(state, 2, 0.0));
            if (!std::isfinite(minimum)) luaL_error(state, "minimum impulse must be finite");
            const auto list = bridge.simulation->contactImpulses(minimum);
            lua_createtable(state, static_cast<int>(list.size()), 0);
            int index = 0;
            for (const auto &contact : list) {
                Instance *a = bridge.instanceForBody(contact.a);
                Instance *b = bridge.instanceForBody(contact.b);
                if (!a || !b) continue;
                lua_createtable(state, 0, 5);
                bridge.push(state, a);
                lua_setfield(state, -2, "A");
                bridge.push(state, b);
                lua_setfield(state, -2, "B");
                pushVector(state, contact.point);
                lua_setfield(state, -2, "Position");
                pushVector(state, contact.normal);
                lua_setfield(state, -2, "Normal");
                lua_pushnumber(state, contact.normalImpulse);
                lua_setfield(state, -2, "Impulse");
                lua_rawseti(state, -2, ++index);
            }
            return 1;
        }

        static int children(lua_State *state) {
            Impl &bridge = from(state);
            Instance *instance = requireInstance(state, 1);
            const auto list = instance->children();
            lua_createtable(state, static_cast<int>(list.size()), 0);
            for (std::size_t i = 0; i < list.size(); ++i) {
                bridge.push(state, list[i]);
                lua_rawseti(state, -2, static_cast<int>(i + 1));
            }
            return 1;
        }

        static int equals(lua_State *state) {
            auto *a = checkUserdata(state, 1);
            auto *b = checkUserdata(state, 2);
            lua_pushboolean(state, a->handle == b->handle);
            return 1;
        }

        // Vignette properties, before the shared names (Color, Enabled) that
        // mean something else on parts and constraints.
        static bool pushVignette(lua_State *state, const VignetteInstance &vignette, const std::string_view key) {
            const render::ScreenVignette &v = vignette.vignette();
            if (key == "Intensity") lua_pushnumber(state, v.intensity);
            else if (key == "Color") scripting::detail::pushColor(state, v.color);
            else if (key == "Radius") lua_pushnumber(state, v.radius);
            else if (key == "Softness") lua_pushnumber(state, v.softness);
            else if (key == "Blur") lua_pushnumber(state, v.blur);
            else if (key == "Enabled") lua_pushboolean(state, vignette.enabled());
            else return false;
            return true;
        }

        static bool setVignette(lua_State *state, VignetteInstance &vignette, const std::string_view key) {
            try {
                if (key == "Intensity") vignette.setIntensity(static_cast<float>(luaL_checknumber(state, 3)));
                else if (key == "Color") vignette.setColor(scripting::detail::checkColor(state, 3));
                else if (key == "Radius") vignette.setRadius(static_cast<float>(luaL_checknumber(state, 3)));
                else if (key == "Softness") vignette.setSoftness(static_cast<float>(luaL_checknumber(state, 3)));
                else if (key == "Blur") vignette.setBlur(static_cast<float>(luaL_checknumber(state, 3)));
                else if (key == "Enabled") vignette.setEnabled(lua_toboolean(state, 3) != 0);
                else return false;
            } catch (const std::invalid_argument &error) {
                luaL_error(state, "%s", error.what());
            }
            return true;
        }

        static int index(lua_State *state) {
            Impl &bridge = from(state);
            Handle &handle = requireHandle(state, 1);
            Instance *instance = handle.instance;
            const std::string_view key{luaL_checkstring(state, 2)};
            switch (handle.family) {
                case Family::Part:
                    if (bridge.indexPart(state, *static_cast<BasePart *>(instance), key)) return 1;
                    break;
                case Family::Vignette:
                    if (pushVignette(state, *static_cast<VignetteInstance *>(instance), key)) return 1;
                    break;
                case Family::Ui:
                    // UI members first: Position, Size, Color, Enabled mean something else there.
                    if (bridge.ui && bridge.ui->pushMember(state, *instance, key)) return 1;
                    break;
                case Family::Constraint:
                    if (scripting::detail::pushConstraintMethod(state, *instance, key)) return 1;
                    break;
                case Family::Other:
                    break;
            }
            if (key == "Name") lua_pushlstring(state, instance->name().data(), instance->name().size());
            else if (key == "Parent") bridge.push(state, instance->parent());
            else if (bridge.indexModel(state, *instance, key)) return 1;
            else if (key == "Destroy") bridge.pushMethod(state, destroy, "Destroy");
            else if (key == "GetChildren") bridge.pushMethod(state, children, "GetChildren");
            else if (key == "GetDescendants") bridge.pushMethod(state, descendants, "GetDescendants");
            else if (key == "FindFirstChild") bridge.pushMethod(state, findFirstChild, "FindFirstChild");
            else if (key == "IsDescendantOf") bridge.pushMethod(state, isDescendantOf, "IsDescendantOf");
            else if (key == "ApplyImpulse") bridge.pushMethod(state, applyImpulse, "ApplyImpulse");
            else if (key == "ApplyForce") bridge.pushMethod(state, applyForce, "ApplyForce");
            else if (key == "MoveKinematic") bridge.pushMethod(state, moveKinematic, "MoveKinematic");
            else if (key == "SetMass") bridge.pushMethod(state, setMass, "SetMass");
            else if (key == "SetDamping") bridge.pushMethod(state, setDamping, "SetDamping");
            else if (key == "SetContinuousCollision") bridge.pushMethod(state, setContinuousCollision, "SetContinuousCollision");
            else if (key == "PFrame" || key == "WorldPFrame") {
                auto *positional = dynamic_cast<PositionalInstance *>(instance);
                if (!positional) luaL_error(state, "Instance has no PFrame");
                scripting::detail::pushPFrame(state, key == "PFrame" ? positional->localPFrame() : positional->worldPFrame());
            } else if (key == "Position") {
                auto *positional = dynamic_cast<PositionalInstance *>(instance);
                if (!positional) luaL_error(state, "Instance has no Position");
                pushVector(state, positional->localPFrame().position);
            } else if (key == "Size" && dynamic_cast<BasePart *>(instance)) {
                // Other classes' Size (Terrain) comes from the registry below.
                pushVector(state, static_cast<BasePart *>(instance)->size());
            } else if (key == "BodyMode") {
                auto *physical = dynamic_cast<PhysicalInstance *>(instance);
                if (!physical) luaL_error(state, "Instance has no BodyMode");
                const char *mode = physical->bodyMode() == physics::BodyMode::Dynamic ? "Dynamic" :
                                   physical->bodyMode() == physics::BodyMode::Kinematic ? "Kinematic" : "Static";
                lua_pushstring(state, mode);
            } else if (key == "Friction" && dynamic_cast<PhysicalInstance *>(instance) != nullptr) {
                // (Other classes' Friction, a Fluid's, comes from the registry below.)
                lua_pushnumber(state, static_cast<PhysicalInstance *>(instance)->friction());
            } else if (key == "AttachmentA" || key == "AttachmentB") {
                auto *constraint = dynamic_cast<Constraint *>(instance);
                if (!constraint) luaL_error(state, "Instance has no attachment endpoints");
                bridge.push(state, key == "AttachmentA" ? constraint->attachmentA() : constraint->attachmentB());
            } else if (key == "Broken") {
                auto *constraint = dynamic_cast<Constraint *>(instance);
                if (!constraint || !bridge.signals) luaL_error(state, "Instance has no Broken signal");
                bridge.signals->pushBroken(state, *constraint);
            } else if ((key == "Enabled" || key == "CollideConnected") && dynamic_cast<Constraint *>(instance)) {
                // Other classes' Enabled (Clouds, ...) comes from the registry below.
                auto *constraint = static_cast<Constraint *>(instance);
                lua_pushboolean(state, key == "Enabled" ? constraint->enabled() : constraint->collideConnected());
            } else if (key == "Shape") {
                auto *part = dynamic_cast<Part *>(instance);
                if (!part) luaL_error(state, "Instance has no Shape");
                lua_pushstring(state, shapeName(part->shape()));
            } else if (key == "CollisionGroup") {
                auto *physical = dynamic_cast<PhysicalInstance *>(instance);
                if (!physical) luaL_error(state, "Instance has no CollisionGroup");
                lua_pushinteger(state, static_cast<lua_Integer>(physical->collisionGroup()));
            } else if (key == "CollisionCategory") {
                auto *physical = dynamic_cast<PhysicalInstance *>(instance);
                if (!physical) luaL_error(state, "Instance has no CollisionCategory");
                lua_pushinteger(state, static_cast<lua_Integer>(physical->collisionCategory()));
            } else if (key == "CollisionMask") {
                auto *physical = dynamic_cast<PhysicalInstance *>(instance);
                if (!physical) luaL_error(state, "Instance has no CollisionMask");
                lua_pushinteger(state, static_cast<lua_Integer>(physical->collisionMask()));
            } else if (key == "SelfCollide") {
                auto *physical = dynamic_cast<PhysicalInstance *>(instance);
                if (!physical) luaL_error(state, "Instance has no SelfCollide");
                lua_pushboolean(state, physical->selfCollide());
            } else if (key == "Color" && dynamic_cast<BasePart *>(instance)) {
                // Other classes' Color (Clouds, Grass) comes from the registry below.
                scripting::detail::pushColor(state, static_cast<BasePart *>(instance)->color());
            } else if (key == "Material" && dynamic_cast<BasePart *>(instance)) {
                // The name of the built-in material set on the part, or "" when
                // it is on the plain default surface.
                const auto *basePart = static_cast<BasePart *>(instance);
                const auto &assigned = basePart->materialOverride();
                const MaterialLibrary *library = bridge.world.materialLibrary();
                std::string_view out = basePart->materialName();
                if (out.empty() && assigned && library)
                    out = library->name(*assigned).value_or(std::string_view{});
                lua_pushlstring(state, out.data(), out.size());
            } else if (key == "Velocity" || key == "AngularVelocity") {
                physics::RigidBody *body = bridge.bodyOf(*instance);
                if (!body) luaL_error(state, "Instance is not in the simulation World");
                pushVector(state, key == "Velocity" ? body->linearVelocity : body->angularVelocity);
            } else if (key == "Gravity" && dynamic_cast<World *>(instance)) {
                if (!bridge.simulation) luaL_error(state, "physics simulation is unavailable");
                pushVector(state, bridge.simulation->gravity());
            } else if (key == "FieldOfView" || key == "NearPlane" || key == "FarPlane") {
                auto *camera = dynamic_cast<CameraInstance *>(instance);
                if (!camera) luaL_error(state, "Instance has no camera projection");
                if (key == "FieldOfView") lua_pushnumber(state, camera->fieldOfViewRadians());
                else lua_pushnumber(state, key == "NearPlane" ? camera->nearPlane() : camera->farPlane());
            } else if (key == "Raycast" && dynamic_cast<World *>(instance)) {
                bridge.pushMethod(state, raycast, "Raycast");
            } else if (key == "GetContacts" && dynamic_cast<World *>(instance)) {
                bridge.pushMethod(state, contacts, "GetContacts");
            } else if (!scripting::detail::pushConstraintMethod(state, *instance, key) &&
                       !scripting::detail::pushSoundMember(state, bridge.audio, *instance, key) &&
                       !(bridge.animation && bridge.animation->pushMember(state, *instance, key)) &&
                       !bridge.pushRegistryProperty(state, *instance, key))
                luaL_error(state, "unknown Instance property");
            return 1;
        }

        static int newIndex(lua_State *state) {
            Impl &bridge = from(state);
            Handle &handle = requireHandle(state, 1);
            Instance *instance = handle.instance;
            const std::string_view key{luaL_checkstring(state, 2)};
            if (bridge.writeGuard)
                if (const std::string why = bridge.writeGuard(state, *instance); !why.empty())
                    luaL_error(state, "%s", why.c_str());
            if (handle.family == Family::Vignette && setVignette(state, *static_cast<VignetteInstance *>(instance), key))
                return 0;
            if (handle.family == Family::Ui && bridge.ui && bridge.ui->setMember(state, *instance, key, 3))
                return 0;
            if (key == "Name") {
                const char *name = luaL_checkstring(state, 3);
                instance->setName(name);
                return 0;
            }
            if (auto *model = dynamic_cast<ModelInstance *>(instance)) {
                if (key == "PrimaryPart") {
                    BasePart *part = nullptr;
                    if (!lua_isnil(state, 3)) {
                        part = dynamic_cast<BasePart *>(requireInstance(state, 3));
                        if (!part) luaL_error(state, "PrimaryPart must be a BasePart");
                    }
                    try { model->setPrimaryPart(part); }
                    catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
                    return 0;
                }
                if (key == "WorldPivot") {
                    const PFrame pivot = scripting::detail::checkPFrame(state, 3);
                    try { model->setWorldPivot(pivot); }
                    catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
                    return 0;
                }
            }
            if (key == "PFrame") {
                auto *positional = dynamic_cast<PositionalInstance *>(instance);
                if (!positional) luaL_error(state, "Instance has no PFrame");
                const PFrame frame = scripting::detail::checkPFrame(state, 3);
                try { positional->setLocalPFrame(frame); }
                catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
                return 0;
            }
            if (key == "Shape") {
                auto *part = dynamic_cast<Part *>(instance);
                if (!part) luaL_error(state, "Instance has no Shape");
                part->setShape(checkShape(state, 3));
                return 0;
            }
            if (key == "CollisionGroup") {
                auto *physical = dynamic_cast<PhysicalInstance *>(instance);
                if (!physical) luaL_error(state, "Instance has no CollisionGroup");
                physical->setCollisionGroup(static_cast<std::uint32_t>(luaL_checkinteger(state, 3)));
                return 0;
            }
            if (key == "CollisionCategory") {
                auto *physical = dynamic_cast<PhysicalInstance *>(instance);
                if (!physical) luaL_error(state, "Instance has no CollisionCategory");
                physical->setCollisionCategory(static_cast<std::uint32_t>(luaL_checkinteger(state, 3)));
                return 0;
            }
            if (key == "CollisionMask") {
                auto *physical = dynamic_cast<PhysicalInstance *>(instance);
                if (!physical) luaL_error(state, "Instance has no CollisionMask");
                physical->setCollisionMask(static_cast<std::uint32_t>(luaL_checkinteger(state, 3)));
                return 0;
            }
            if (key == "SelfCollide") {
                auto *physical = dynamic_cast<PhysicalInstance *>(instance);
                if (!physical) luaL_error(state, "Instance has no SelfCollide");
                physical->setSelfCollide(lua_toboolean(state, 3) != 0);
                return 0;
            }
            if (key == "Color" && dynamic_cast<BasePart *>(instance)) {
                static_cast<BasePart *>(instance)->setColor(scripting::detail::checkColor(state, 3));
                return 0;
            }
            if (key == "Material" && dynamic_cast<BasePart *>(instance)) {
                const char *name = luaL_checkstring(state, 3);
                auto *basePart = static_cast<BasePart *>(instance);
                if (name[0] == '\0') {  // "" returns the part to the plain surface
                    basePart->setMaterialName({});
                    return 0;
                }
                const MaterialLibrary *library = bridge.world.materialLibrary();
                if (!library) {
                    // No renderer (headless): keep the name; it resolves when one exists.
                    basePart->setMaterialName(name);
                    return 0;
                }
                const std::optional<render::MaterialId> id = library->id(name);
                if (!id) luaL_error(state, "unknown Material '%s'", name);
                // The name is what a saved scene keeps; the id is cached beside it.
                basePart->setMaterialName(name);
                basePart->bindMaterialId(id);
                return 0;
            }
            if (key == "Friction" && dynamic_cast<PhysicalInstance *>(instance) != nullptr) {
                auto *physical = static_cast<PhysicalInstance *>(instance);
                try { physical->setFriction(static_cast<float>(luaL_checknumber(state, 3))); }
                catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
                return 0;
            }
            if (key == "Velocity" || key == "AngularVelocity") {
                auto *physical = dynamic_cast<PhysicalInstance *>(instance);
                if (!physical || !bridge.simulation) luaL_error(state, "Instance is not in the simulation World");
                const auto handle = bridge.simulation->bodyFor(*physical);
                if (!handle) luaL_error(state, "Instance is not in the simulation World");
                const glm::vec3 value = checkVector(state, 3);
                try {
                    if (key == "Velocity") bridge.simulation->setLinearVelocity(*handle, value);
                    else bridge.simulation->setAngularVelocity(*handle, value);
                } catch (const std::invalid_argument &error) {
                    luaL_error(state, "%s", error.what());
                }
                return 0;
            }
            if (key == "Gravity" && dynamic_cast<World *>(instance)) {
                if (!bridge.simulation) luaL_error(state, "physics simulation is unavailable");
                const glm::vec3 value = checkVector(state, 3);
                try { bridge.simulation->setGravity(value); }
                catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
                return 0;
            }
            if (key == "FieldOfView") {
                auto *camera = dynamic_cast<CameraInstance *>(instance);
                if (!camera) luaL_error(state, "Instance has no camera projection");
                const float value = static_cast<float>(luaL_checknumber(state, 3));
                try { camera->setPerspective(value, camera->nearPlane(), camera->farPlane()); }
                catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
                return 0;
            }
            if (key == "Position" || (key == "Size" && dynamic_cast<BasePart *>(instance))) {
                const glm::vec3 value = checkVector(state, 3);
                try {
                    if (key == "Position") {
                        auto *positional = dynamic_cast<PositionalInstance *>(instance);
                        if (!positional) luaL_error(state, "Instance has no Position");
                        positional->setPosition(value);
                    } else {
                        auto *part = dynamic_cast<BasePart *>(instance);
                        if (!part) luaL_error(state, "Instance has no Size");
                        part->setSize(value);
                    }
                } catch (const std::invalid_argument &error) {
                    luaL_error(state, "%s", error.what());
                }
                return 0;
            }
            if (key == "BodyMode") {
                auto *physical = dynamic_cast<PhysicalInstance *>(instance);
                if (!physical) luaL_error(state, "Instance has no BodyMode");
                const std::string_view mode{luaL_checkstring(state, 3)};
                physics::BodyMode value;
                if (mode == "Static") value = physics::BodyMode::Static;
                else if (mode == "Dynamic") value = physics::BodyMode::Dynamic;
                else if (mode == "Kinematic") value = physics::BodyMode::Kinematic;
                else luaL_error(state, "invalid BodyMode");
                try { physical->setBodyMode(value); }
                catch (const std::invalid_argument &error) { luaL_error(state, "%s", error.what()); }
                return 0;
            }
            if (key == "AttachmentA" || key == "AttachmentB") {
                auto *constraint = dynamic_cast<Constraint *>(instance);
                if (!constraint) luaL_error(state, "Instance has no attachment endpoints");
                auto *endpoint = lua_isnil(state, 3) ? nullptr : dynamic_cast<Attachment *>(requireInstance(state, 3));
                if (!lua_isnil(state, 3) && !endpoint) luaL_error(state, "endpoint must be an Attachment");
                try {
                    constraint->setAttachments(key == "AttachmentA" ? endpoint : constraint->attachmentA(),
                                               key == "AttachmentB" ? endpoint : constraint->attachmentB());
                } catch (const std::invalid_argument &error) {
                    luaL_error(state, "%s", error.what());
                }
                return 0;
            }
            if ((key == "Enabled" || key == "CollideConnected") && dynamic_cast<Constraint *>(instance)) {
                auto *constraint = static_cast<Constraint *>(instance);
                const bool value = luaL_checkboolean(state, 3);
                if (key == "Enabled") constraint->setEnabled(value);
                else constraint->setCollideConnected(value);
                return 0;
            }
            if (key == "Parent") {
                Instance *parent = lua_isnil(state, 3) ? nullptr : requireInstance(state, 3);
                if (instance == &bridge.world) luaL_error(state, "cannot reparent World");
                if (instance->parent() == parent) return 0;
                for (Instance *ancestor = parent; ancestor; ancestor = ancestor->parent())
                    if (ancestor == instance) luaL_error(state, "parenting would create an Instance cycle");
                if (parent && (parent->isDestroying() || parent->isDestroyed() ||
                               parent->hasClassAttribute(ClassAttribute::Service)))
                    luaL_error(state, "invalid Instance parent");
                try {
                    if (parent && instance->parent()) parent->reparentChild(*instance);
                    else if (parent) {
                        auto found = bridge.detached.find(instance);
                        if (found == bridge.detached.end()) luaL_error(state, "Instance is not owned by this runtime");
                        auto ownership = std::move(found->second);
                        bridge.detached.erase(found);
                        parent->addChild(std::move(ownership));
                    } else if (instance->parent()) {
                        auto ownership = instance->parent()->removeChild(*instance);
                        bridge.detached.emplace(instance, std::move(ownership));
                    }
                } catch (const std::logic_error &error) {
                    luaL_error(state, "%s", error.what());
                }
                return 0;
            }
            if (scripting::detail::setSoundMember(state, *instance, key, 3)) return 0;
            if (bridge.animation && bridge.animation->setMember(state, *instance, key, 3)) return 0;
            if (bridge.setRegistryProperty(state, *instance, key, 3)) return 0;
            luaL_error(state, "unknown or read-only Instance property");
        }

        void installCamera(lua_State *state, CameraInstance *camera) {
            lua_getglobal(state, "game");
            if (!lua_istable(state, -1)) {
                lua_pop(state, 1);
                return;
            }
            push(state, camera);
            // Published before the runtime seals globals for script execution.
            lua_setfield(state, -2, "Camera");
            lua_pop(state, 1);
        }

        void install(lua_State *state) {
            luaL_newmetatable(state, instanceMetatable);
            pushMethod(state, index, "Instance.__index");
            lua_setfield(state, -2, "__index");
            pushMethod(state, newIndex, "Instance.__newindex");
            lua_setfield(state, -2, "__newindex");
            lua_pushcfunction(state, equals, "Instance.__eq");
            lua_setfield(state, -2, "__eq");
            lua_pushstring(state, "locked");
            lua_setfield(state, -2, "__metatable");
            lua_setreadonly(state, -1, true);
            lua_setuserdatametatable(state, scripting::detail::InstanceUserdata);
            lua_setuserdatadtor(state, scripting::detail::InstanceUserdata, [](lua_State *, void *storage) {
                static_cast<Userdata *>(storage)->~Userdata();
            });

            scripting::detail::installValues(state);
            lua_newtable(state);
            pushMethod(state, create, "Instance.new");
            lua_setfield(state, -2, "new");
            lua_setglobal(state, "Instance");
            lua_newtable(state);
            lua_pushcfunction(state, vectorNew, "Vector3.new");
            lua_setfield(state, -2, "new");
            lua_setglobal(state, "Vector3");
            lua_newtable(state);
            push(state, &world);
            lua_setfield(state, -2, "World");
            lua_setglobal(state, "game");
        }

        World &world;
        physics::Simulation *simulation;
        RunServiceBridge *signals;
        AudioServiceBridge *audio{};
        UiBridge *ui{};
        AnimationBridge *animation{};
        reflection::PropertyContext assets;
        std::unordered_map<Instance *, std::unique_ptr<Instance>> detached;
        std::unordered_map<Instance *, std::weak_ptr<Handle>> handles;
    };

    InstanceBridge::InstanceBridge(World &world, physics::Simulation *simulation, RunServiceBridge *signals)
        : impl_{std::make_unique<Impl>(world, simulation, signals)} {}
    InstanceBridge::~InstanceBridge() = default;
    void InstanceBridge::install(lua_State *state) { impl_->install(state); }
    void InstanceBridge::setWriteGuard(std::function<std::string(lua_State *, Instance &)> guard) { impl_->writeGuard = std::move(guard); }
    void InstanceBridge::setCreateHook(std::function<void(lua_State *, Instance &)> hook) { impl_->createHook = std::move(hook); }
    void InstanceBridge::pushInstance(lua_State *state, Instance *instance) { impl_->push(state, instance); }
    Instance *InstanceBridge::instanceAt(lua_State *state, int index) { return instanceFromScript(state, index); }
    void InstanceBridge::setCamera(lua_State *state, CameraInstance *camera) {
        impl_->installCamera(state, camera);
    }
    void InstanceBridge::setAudio(AudioServiceBridge *audio) { impl_->audio = audio; }
    void InstanceBridge::setUi(UiBridge *ui) { impl_->ui = ui; }
    void InstanceBridge::setAnimation(AnimationBridge *animation) { impl_->animation = animation; }
    void InstanceBridge::setPropertyContext(reflection::PropertyContext context) { impl_->assets = std::move(context); }
}
