#include "engine/scripting/detail/instance_bridge.hxx"
#include "engine/scripting/detail/constraint_bridge.hxx"
#include "engine/scripting/detail/value_bridge.hxx"
#include "engine/scripting/detail/run_service_bridge.hxx"

#include <cmath>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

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
#include "engine/render/light_instance.hxx"
#include "engine/render/part_instance.hxx"
#include "lua.h"
#include "lualib.h"

namespace york::engine {
    namespace {
        constexpr const char *instanceMetatable = "York.Instance";

        struct Handle {
            Instance *instance{};
            Event<Instance *>::Connection destroying;
            ~Handle() { destroying.disconnect(); }
        };

        struct Userdata {
            std::shared_ptr<Handle> handle;
        };

        Instance *requireInstance(lua_State *state, int index) {
            auto *value = static_cast<Userdata *>(luaL_checkudata(state, index, instanceMetatable));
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
            auto *value = static_cast<Userdata *>(lua_newuserdatadtor(state, sizeof(Userdata), [](lua_State *, void *storage) {
                static_cast<Userdata *>(storage)->~Userdata();
            }));
            new (value) Userdata{std::move(handle)};
            luaL_getmetatable(state, instanceMetatable);
            lua_setmetatable(state, -2);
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
            } else luaL_error(state, "unknown Instance class");
            Instance *raw = instance.get();
            bridge.detached.emplace(raw, std::move(instance));
            bridge.push(state, raw);
            return 1;
        }

        static int destroy(lua_State *state) {
            Impl &bridge = from(state);
            Instance *instance = requireInstance(state, 1);
            if (instance == &bridge.world) luaL_error(state, "cannot destroy World");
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

        physics::RigidBody *bodyOf(Instance &instance) {
            auto *physical = dynamic_cast<PhysicalInstance *>(&instance);
            if (!physical || !simulation) return nullptr;
            const auto handle = simulation->bodyFor(*physical);
            return handle ? const_cast<physics::RigidBody *>(simulation->body(*handle)) : nullptr;
        }

        Instance *instanceForBody(const physics::BodyHandle handle) const {
            if (!simulation) return nullptr;
            for (Instance *descendant : world.descendants()) {
                auto *physical = dynamic_cast<PhysicalInstance *>(descendant);
                if (!physical) continue;
                const auto candidate = simulation->bodyFor(*physical);
                if (candidate && *candidate == handle) return descendant;
            }
            return nullptr;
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
            if (!lua_isnoneornil(state, 5)) {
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
            auto *a = static_cast<Userdata *>(luaL_checkudata(state, 1, instanceMetatable));
            auto *b = static_cast<Userdata *>(luaL_checkudata(state, 2, instanceMetatable));
            lua_pushboolean(state, a->handle == b->handle);
            return 1;
        }

        static int index(lua_State *state) {
            Impl &bridge = from(state);
            Instance *instance = requireInstance(state, 1);
            const std::string_view key{luaL_checkstring(state, 2)};
            if (key == "Name") lua_pushlstring(state, instance->name().data(), instance->name().size());
            else if (key == "Parent") bridge.push(state, instance->parent());
            else if (key == "Destroy") bridge.pushMethod(state, destroy, "Destroy");
            else if (key == "GetChildren") bridge.pushMethod(state, children, "GetChildren");
            else if (key == "GetDescendants") bridge.pushMethod(state, descendants, "GetDescendants");
            else if (key == "FindFirstChild") bridge.pushMethod(state, findFirstChild, "FindFirstChild");
            else if (key == "IsDescendantOf") bridge.pushMethod(state, isDescendantOf, "IsDescendantOf");
            else if (key == "ApplyImpulse") bridge.pushMethod(state, applyImpulse, "ApplyImpulse");
            else if (key == "ApplyForce") bridge.pushMethod(state, applyForce, "ApplyForce");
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
            } else if (key == "Size") {
                auto *part = dynamic_cast<BasePart *>(instance);
                if (!part) luaL_error(state, "Instance has no Size");
                pushVector(state, part->size());
            } else if (key == "BodyMode") {
                auto *physical = dynamic_cast<PhysicalInstance *>(instance);
                if (!physical) luaL_error(state, "Instance has no BodyMode");
                const char *mode = physical->bodyMode() == physics::BodyMode::Dynamic ? "Dynamic" :
                                   physical->bodyMode() == physics::BodyMode::Kinematic ? "Kinematic" : "Static";
                lua_pushstring(state, mode);
            } else if (key == "AttachmentA" || key == "AttachmentB") {
                auto *constraint = dynamic_cast<Constraint *>(instance);
                if (!constraint) luaL_error(state, "Instance has no attachment endpoints");
                bridge.push(state, key == "AttachmentA" ? constraint->attachmentA() : constraint->attachmentB());
            } else if (key == "Broken") {
                auto *constraint = dynamic_cast<Constraint *>(instance);
                if (!constraint || !bridge.signals) luaL_error(state, "Instance has no Broken signal");
                bridge.signals->pushBroken(state, *constraint);
            } else if (key == "Enabled" || key == "CollideConnected") {
                auto *constraint = dynamic_cast<Constraint *>(instance);
                if (!constraint) luaL_error(state, "Instance is not a Constraint");
                lua_pushboolean(state, key == "Enabled" ? constraint->enabled() : constraint->collideConnected());
            } else if (key == "Shape") {
                auto *part = dynamic_cast<Part *>(instance);
                if (!part) luaL_error(state, "Instance has no Shape");
                lua_pushstring(state, shapeName(part->shape()));
            } else if (key == "Color") {
                auto *part = dynamic_cast<BasePart *>(instance);
                if (!part) luaL_error(state, "Instance has no Color");
                scripting::detail::pushColor(state, part->color());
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
            } else if (!scripting::detail::pushConstraintMethod(state, *instance, key))
                luaL_error(state, "unknown Instance property");
            return 1;
        }

        static int newIndex(lua_State *state) {
            Impl &bridge = from(state);
            Instance *instance = requireInstance(state, 1);
            const std::string_view key{luaL_checkstring(state, 2)};
            if (key == "Name") {
                const char *name = luaL_checkstring(state, 3);
                instance->setName(name);
                return 0;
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
            if (key == "Color") {
                auto *part = dynamic_cast<BasePart *>(instance);
                if (!part) luaL_error(state, "Instance has no Color");
                part->setColor(scripting::detail::checkColor(state, 3));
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
            if (key == "Position" || key == "Size") {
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
            if (key == "Enabled" || key == "CollideConnected") {
                auto *constraint = dynamic_cast<Constraint *>(instance);
                if (!constraint) luaL_error(state, "Instance is not a Constraint");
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
            lua_pop(state, 1);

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
        std::unordered_map<Instance *, std::unique_ptr<Instance>> detached;
        std::unordered_map<Instance *, std::weak_ptr<Handle>> handles;
    };

    InstanceBridge::InstanceBridge(World &world, physics::Simulation *simulation, RunServiceBridge *signals)
        : impl_{std::make_unique<Impl>(world, simulation, signals)} {}
    InstanceBridge::~InstanceBridge() = default;
    void InstanceBridge::install(lua_State *state) { impl_->install(state); }
    void InstanceBridge::setCamera(lua_State *state, CameraInstance *camera) {
        impl_->installCamera(state, camera);
    }
}
