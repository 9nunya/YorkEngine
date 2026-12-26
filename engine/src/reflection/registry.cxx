#include "engine/reflection/reflection.hxx"

#include <algorithm>
#include <unordered_map>
#include <typeinfo>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <stdexcept>

#include <glm/gtc/constants.hpp>

#include "engine/animation/animator_instance.hxx"
#include "engine/animation/motion_matcher_instance.hxx"
#include "engine/audio/sound_instance.hxx"
#include "engine/particles/particle_emitter.hxx"
#include "engine/render/vignette_instance.hxx"
#include "engine/core/instance.hxx"
#include "engine/core/model_instance.hxx"
#include "engine/core/observer_instance.hxx"
#include "engine/core/positional_instance.hxx"
#include "engine/core/world/world.hxx"
#include "engine/fluid/fluid_instance.hxx"
#include "engine/fluid/fluid_material.hxx"
#include "engine/fluid/water_body.hxx"
#include "engine/physics/instances/attachment.hxx"
#include "engine/physics/instances/constraints/ball_socket_constraint.hxx"
#include "engine/physics/instances/constraints/constraint.hxx"
#include "engine/physics/instances/constraints/hinge_constraint.hxx"
#include "engine/physics/instances/constraints/motor_constraint.hxx"
#include "engine/physics/instances/constraints/prismatic_constraint.hxx"
#include "engine/physics/instances/constraints/spring_constraint.hxx"
#include "engine/physics/instances/constraints/weld_constraint.hxx"
#include "engine/physics/instances/physical_instance.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/render/base_part.hxx"
#include "engine/render/camera_instance.hxx"
#include "engine/render/effect_instances.hxx"
#include "engine/render/environment_instances.hxx"
#include "engine/render/landscape_instances.hxx"
#include "engine/render/light_instance.hxx"
#include "engine/render/mesh_part_instance.hxx"
#include "engine/render/part_instance.hxx"
#include "engine/render/terrain_surface.hxx"
#include "engine/ui/gui_object.hxx"

namespace york::engine::reflection {
    namespace {
        // ---- value access ------------------------------------------------

        [[nodiscard]] bool asBool(const PropertyValue &value) {
            if (const auto *v = std::get_if<bool>(&value)) return *v;
            throw std::invalid_argument("expected a boolean");
        }

        [[nodiscard]] float asFloat(const PropertyValue &value) {
            const auto *v = std::get_if<double>(&value);
            if (v == nullptr)
                throw std::invalid_argument("expected a number");
            if (!std::isfinite(*v))
                throw std::invalid_argument("number must be finite");
            return static_cast<float>(*v);
        }

        // Limits ("break at", "max force") may be +infinity: no limit.
        [[nodiscard]] float asLimit(const PropertyValue &value) {
            const auto *v = std::get_if<double>(&value);
            if (v == nullptr)
                throw std::invalid_argument("expected a number");
            if (std::isnan(*v))
                throw std::invalid_argument("number must not be NaN");
            if (*v < 0.0)
                throw std::invalid_argument("limits must not be negative");
            return static_cast<float>(*v);
        }

        [[nodiscard]] const std::string &asString(const PropertyValue &value) {
            if (const auto *v = std::get_if<std::string>(&value)) return *v;
            throw std::invalid_argument("expected text");
        }

        [[nodiscard]] glm::vec3 asVector(const PropertyValue &value) {
            const auto *v = std::get_if<glm::vec3>(&value);
            if (v == nullptr)
                throw std::invalid_argument("expected a Vector3");
            if (!std::isfinite(v->x) || !std::isfinite(v->y) || !std::isfinite(v->z))
                throw std::invalid_argument("Vector3 components must be finite");
            return *v;
        }

        [[nodiscard]] glm::quat asRotation(const PropertyValue &value) {
            const auto *v = std::get_if<glm::quat>(&value);
            if (v == nullptr)
                throw std::invalid_argument("expected a rotation");
            const float length = glm::length(*v);
            if (!std::isfinite(length) || length < 1.0e-6f)
                throw std::invalid_argument("rotation must be a non-zero quaternion");
            return *v / length;
        }

        [[nodiscard]] Instance *asInstance(const PropertyValue &value) {
            if (const auto *v = std::get_if<Instance *>(&value)) return *v;
            throw std::invalid_argument("expected an Instance reference");
        }

        [[nodiscard]] double degrees(const float radians) {
            return static_cast<double>(glm::degrees(radians));
        }

        [[nodiscard]] float radians(const PropertyValue &value) {
            return glm::radians(asFloat(value));
        }

        void requireNonNegative(const float value, const char *what) {
            if (value < 0.0f)
                throw std::invalid_argument(std::string{what} + " must not be negative");
        }

        // ---- property builders -------------------------------------------

        // Wraps a typed getter/setter pair so the registry can call it on any
        // Instance; the class predicate guarantees the cast succeeds.
        template <typename T>
        PropertyInfo property(const std::string_view name, const std::string_view category,
                              const PropertyType type,
                              std::function<PropertyValue(const T &)> get,
                              std::function<void(T &, const PropertyValue &)> set,
                              const std::string_view unit = {}) {
            PropertyInfo info;
            info.name = name;
            info.category = category;
            info.type = type;
            info.unit = unit;
            info.get = [get = std::move(get)](const Instance &instance, const PropertyContext &)
                -> std::optional<PropertyValue> {
                const auto *typed = dynamic_cast<const T *>(&instance);
                if (typed == nullptr)
                    return std::nullopt;
                return get(*typed);
            };
            if (set) {
                info.set = [set = std::move(set)](Instance &instance, const PropertyValue &value,
                                                  const PropertyContext &) {
                    auto *typed = dynamic_cast<T *>(&instance);
                    if (typed == nullptr)
                        throw std::invalid_argument("property does not apply to this Instance");
                    set(*typed, value);
                };
            }
            return info;
        }

        PropertyInfo withRange(PropertyInfo info, const double minimum, const double maximum,
                               const double dragSpeed) {
            info.minimum = minimum;
            info.maximum = maximum;
            info.dragSpeed = dragSpeed;
            return info;
        }

        PropertyInfo withOptions(PropertyInfo info, std::vector<std::string_view> options) {
            info.enumOptions = std::move(options);
            return info;
        }

        PropertyInfo runtimeOnly(PropertyInfo info) {
            info.serialized = false;
            return info;
        }

        template <typename T>
        std::function<bool(const Instance &)> isA() {
            return [](const Instance &instance) { return dynamic_cast<const T *>(&instance) != nullptr; };
        }

        template <typename T>
        std::function<std::unique_ptr<Instance>()> factory(std::string defaultName) {
            return [defaultName = std::move(defaultName)]() -> std::unique_ptr<Instance> {
                auto created = std::make_unique<T>();
                created->setName(defaultName);
                return created;
            };
        }

        // ---- enum names ----------------------------------------------------

        [[nodiscard]] std::string_view bodyModeName(const physics::BodyMode mode) {
            switch (mode) {
                case physics::BodyMode::Static: return "Static";
                case physics::BodyMode::Kinematic: return "Kinematic";
                case physics::BodyMode::Dynamic: return "Dynamic";
            }
            return "Static";
        }

        [[nodiscard]] physics::BodyMode bodyModeFrom(const std::string &name) {
            if (name == "Static") return physics::BodyMode::Static;
            if (name == "Kinematic") return physics::BodyMode::Kinematic;
            if (name == "Dynamic") return physics::BodyMode::Dynamic;
            throw std::invalid_argument("BodyMode must be Static, Kinematic or Dynamic");
        }

        [[nodiscard]] std::string_view shapeName(const Part::Shape shape) {
            switch (shape) {
                case Part::Shape::Box: return "Box";
                case Part::Shape::Cylinder: return "Cylinder";
                case Part::Shape::Ball: return "Ball";
                case Part::Shape::Capsule: return "Capsule";
            }
            return "Box";
        }

        [[nodiscard]] Part::Shape shapeFrom(const std::string &name) {
            if (name == "Box") return Part::Shape::Box;
            if (name == "Cylinder") return Part::Shape::Cylinder;
            if (name == "Ball") return Part::Shape::Ball;
            if (name == "Capsule") return Part::Shape::Capsule;
            throw std::invalid_argument("Shape must be Box, Cylinder, Ball or Capsule");
        }

        [[nodiscard]] std::string_view lightTypeName(const types::LightType type) {
            switch (type) {
                case types::LightType::Directional: return "Directional";
                case types::LightType::Point: return "Point";
                case types::LightType::Spot: return "Spot";
            }
            return "Directional";
        }

        [[nodiscard]] types::LightType lightTypeFrom(const std::string &name) {
            if (name == "Directional") return types::LightType::Directional;
            if (name == "Point") return types::LightType::Point;
            if (name == "Spot") return types::LightType::Spot;
            throw std::invalid_argument("Light type must be Directional, Point or Spot");
        }

        // Light parameters are edited one field at a time on a copy.
        template <typename Apply>
        void editLight(LightInstance &instance, Apply apply) {
            types::Light light = instance.light();
            apply(light);
            instance.setLight(light);
        }

        // ---- per-class tables ----------------------------------------------

        ClassInfo instanceClass() {
            ClassInfo info{
                .name = "Instance",
                .insertCategory = "Basic",
                .create = factory<Instance>("Folder"),
                .matches = [](const Instance &) { return true; },
            };
            info.properties.push_back(property<Instance>(
                "Name", "Data", PropertyType::String,
                [](const Instance &i) -> PropertyValue { return i.name(); },
                [](Instance &i, const PropertyValue &v) {
                    if (asString(v).empty())
                        throw std::invalid_argument("Name must not be empty");
                    i.setName(asString(v));
                }));
            return info;
        }

        ClassInfo positionalClass() {
            ClassInfo info{.name = "PositionalInstance", .base = "Instance", .matches = isA<PositionalInstance>()};
            info.properties.push_back(withRange(property<PositionalInstance>(
                "Position", "Transform", PropertyType::Vector3,
                [](const PositionalInstance &i) -> PropertyValue { return i.localPFrame().position; },
                [](PositionalInstance &i, const PropertyValue &v) { i.setPosition(asVector(v)); },
                "m"), -1.0e6, 1.0e6, 0.05));
            info.properties.push_back(property<PositionalInstance>(
                "Orientation", "Transform", PropertyType::Rotation,
                [](const PositionalInstance &i) -> PropertyValue { return i.localPFrame().rotation; },
                [](PositionalInstance &i, const PropertyValue &v) { i.setRotation(asRotation(v)); },
                "°"));
            return info;
        }

        ClassInfo physicalClass() {
            ClassInfo info{.name = "PhysicalInstance", .base = "PositionalInstance", .matches = isA<PhysicalInstance>()};
            info.properties.push_back(withOptions(property<PhysicalInstance>(
                "BodyMode", "Physics", PropertyType::Enum,
                [](const PhysicalInstance &i) -> PropertyValue { return std::string{bodyModeName(i.bodyMode())}; },
                [](PhysicalInstance &i, const PropertyValue &v) { i.setBodyMode(bodyModeFrom(asString(v))); }),
                {"Static", "Kinematic", "Dynamic"}));
            info.properties.push_back(withRange(property<PhysicalInstance>(
                "Mass", "Physics", PropertyType::Number,
                [](const PhysicalInstance &i) -> PropertyValue { return static_cast<double>(i.mass()); },
                [](PhysicalInstance &i, const PropertyValue &v) {
                    const float mass = asFloat(v);
                    requireNonNegative(mass, "Mass");
                    i.setMass(mass);
                }, "kg"), 0.0, 1.0e6, 0.1));
            info.properties.push_back(withRange(property<PhysicalInstance>(
                "LinearDamping", "Physics", PropertyType::Number,
                [](const PhysicalInstance &i) -> PropertyValue { return static_cast<double>(i.linearDamping()); },
                [](PhysicalInstance &i, const PropertyValue &v) {
                    const float damping = asFloat(v);
                    requireNonNegative(damping, "LinearDamping");
                    i.setDamping(damping, i.angularDamping());
                }, "1/s"), 0.0, 100.0, 0.01));
            info.properties.push_back(withRange(property<PhysicalInstance>(
                "AngularDamping", "Physics", PropertyType::Number,
                [](const PhysicalInstance &i) -> PropertyValue { return static_cast<double>(i.angularDamping()); },
                [](PhysicalInstance &i, const PropertyValue &v) {
                    const float damping = asFloat(v);
                    requireNonNegative(damping, "AngularDamping");
                    i.setDamping(i.linearDamping(), damping);
                }, "1/s"), 0.0, 100.0, 0.01));
            info.properties.push_back(withRange(property<PhysicalInstance>(
                "Friction", "Physics", PropertyType::Number,
                [](const PhysicalInstance &i) -> PropertyValue { return static_cast<double>(i.friction()); },
                [](PhysicalInstance &i, const PropertyValue &v) {
                    const float friction = asFloat(v);
                    requireNonNegative(friction, "Friction");
                    i.setFriction(friction);
                }, ""), 0.0, 4.0, 0.01));
            info.properties.push_back(property<PhysicalInstance>(
                "CanCollide", "Physics", PropertyType::Bool,
                [](const PhysicalInstance &i) -> PropertyValue { return i.canCollide(); },
                [](PhysicalInstance &i, const PropertyValue &v) { i.setCanCollide(asBool(v)); }));
            info.properties.push_back(property<PhysicalInstance>(
                "FluidCollide", "Physics", PropertyType::Bool,
                [](const PhysicalInstance &i) -> PropertyValue { return i.fluidCollide(); },
                [](PhysicalInstance &i, const PropertyValue &v) { i.setFluidCollide(asBool(v)); }));
            info.properties.push_back(property<PhysicalInstance>(
                "ContinuousCollision", "Physics", PropertyType::Bool,
                [](const PhysicalInstance &i) -> PropertyValue { return i.continuousCollision(); },
                [](PhysicalInstance &i, const PropertyValue &v) { i.setContinuousCollision(asBool(v)); }));

            // Live body state: shown while simulating, never saved.
            for (const bool angular : {false, true}) {
                PropertyInfo velocity;
                velocity.name = angular ? "AngularVelocity" : "Velocity";
                velocity.category = "Physics";
                velocity.type = PropertyType::Vector3;
                velocity.unit = angular ? "rad/s" : "m/s";
                velocity.get = [angular](const Instance &instance, const PropertyContext &context)
                    -> std::optional<PropertyValue> {
                    const auto *physical = dynamic_cast<const PhysicalInstance *>(&instance);
                    if (physical == nullptr || context.simulation == nullptr)
                        return std::nullopt;
                    const auto handle = context.simulation->bodyFor(*physical);
                    const auto *body = handle ? context.simulation->body(*handle) : nullptr;
                    if (body == nullptr)
                        return std::nullopt;
                    return angular ? body->angularVelocity : body->linearVelocity;
                };
                velocity.set = [angular](Instance &instance, const PropertyValue &value,
                                         const PropertyContext &context) {
                    auto *physical = dynamic_cast<PhysicalInstance *>(&instance);
                    if (physical == nullptr || context.simulation == nullptr)
                        throw std::invalid_argument("velocity needs a running simulation");
                    const auto handle = context.simulation->bodyFor(*physical);
                    if (!handle)
                        throw std::invalid_argument("this Instance has no simulated body");
                    if (angular) context.simulation->setAngularVelocity(*handle, asVector(value));
                    else context.simulation->setLinearVelocity(*handle, asVector(value));
                };
                info.properties.push_back(runtimeOnly(std::move(velocity)));
            }
            return info;
        }

        ClassInfo basePartClass() {
            ClassInfo info{.name = "BasePart", .base = "PhysicalInstance", .matches = isA<BasePart>()};
            info.properties.push_back(withRange(property<BasePart>(
                "Size", "Transform", PropertyType::Vector3,
                [](const BasePart &i) -> PropertyValue { return i.size(); },
                [](BasePart &i, const PropertyValue &v) {
                    const glm::vec3 size = asVector(v);
                    if (size.x <= 0.0f || size.y <= 0.0f || size.z <= 0.0f)
                        throw std::invalid_argument("Size components must be greater than 0");
                    i.setSize(size);
                }, "m"), 0.001, 1.0e5, 0.05));
            info.properties.push_back(property<BasePart>(
                "Color", "Appearance", PropertyType::Color,
                [](const BasePart &i) -> PropertyValue { return i.color(); },
                [](BasePart &i, const PropertyValue &v) { i.setColor(glm::clamp(asVector(v), 0.0f, 1.0f)); }));
            info.properties.push_back(withRange(property<BasePart>(
                "RoughnessOverride", "Appearance", PropertyType::Number,
                [](const BasePart &i) -> PropertyValue { return static_cast<double>(i.roughnessOverride()); },
                [](BasePart &i, const PropertyValue &v) { i.setRoughnessOverride(asFloat(v)); }), -1.0, 1.0, 0.05));
            {
                // Resolved to a MaterialId by the VisualScene; omitted from
                // scenes while empty so plain parts stay terse.
                auto material = property<BasePart>(
                    "Material", "Appearance", PropertyType::String,
                    [](const BasePart &i) -> PropertyValue { return i.materialName(); },
                    [](BasePart &i, const PropertyValue &v) { i.setMaterialName(asString(v)); });
                material.authored = [](const Instance &i) {
                    return !static_cast<const BasePart &>(i).materialName().empty();
                };
                info.properties.push_back(std::move(material));
            }
            info.properties.push_back(property<BasePart>(
                "Visible", "Appearance", PropertyType::Bool,
                [](const BasePart &i) -> PropertyValue { return i.visible(); },
                [](BasePart &i, const PropertyValue &v) { i.setVisible(asBool(v)); }));
            return info;
        }

        ClassInfo partClass() {
            ClassInfo info{
                .name = "Part",
                .base = "BasePart",
                .insertCategory = "Basic",
                .create = factory<Part>("Part"),
                .matches = isA<Part>(),
            };
            info.properties.push_back(withOptions(property<Part>(
                "Shape", "Appearance", PropertyType::Enum,
                [](const Part &i) -> PropertyValue { return std::string{shapeName(i.shape())}; },
                [](Part &i, const PropertyValue &v) { i.setShape(shapeFrom(asString(v))); }),
                {"Box", "Cylinder", "Ball", "Capsule"}));
            return info;
        }

        ClassInfo meshPartClass() {
            ClassInfo info{
                .name = "MeshPart",
                .base = "BasePart",
                .insertCategory = "Basic",
                .create = [] {
                    return std::unique_ptr<Instance>{std::make_unique<MeshPartInstance>(render::MeshId{}, "MeshPart")};
                },
                .matches = isA<MeshPartInstance>(),
            };
            PropertyInfo mesh;
            mesh.name = "MeshAsset";
            mesh.category = "Appearance";
            mesh.type = PropertyType::String;
            mesh.get = [](const Instance &instance, const PropertyContext &) -> std::optional<PropertyValue> {
                const auto *part = dynamic_cast<const MeshPartInstance *>(&instance);
                if (part == nullptr)
                    return std::nullopt;
                return part->meshAsset();
            };
            mesh.set = [](Instance &instance, const PropertyValue &value, const PropertyContext &context) {
                auto *part = dynamic_cast<MeshPartInstance *>(&instance);
                if (part == nullptr)
                    throw std::invalid_argument("MeshAsset only applies to MeshPart");
                const std::string &assetId = asString(value);
                std::optional<render::MeshId> mesh;
                std::shared_ptr<const SkinnedMeshSource> skin;
                if (!assetId.empty() && context.resolveMesh)
                    mesh = context.resolveMesh(assetId);
                // A mesh with a skin deforms; one without stays static.
                if (!assetId.empty() && context.resolveSkin)
                    skin = context.resolveSkin(assetId);
                part->setMeshBounds(!assetId.empty() && context.resolveMeshBounds
                                        ? context.resolveMeshBounds(assetId)
                                        : std::nullopt);
                // An unresolvable ID is kept so the reference is not lost; the
                // part just draws nothing until the asset exists again.
                part->setMeshAsset(assetId, mesh.value_or(render::MeshId{}), std::move(skin));
            };
            info.properties.push_back(std::move(mesh));
            // Stain atlases: left out of scenes until set, so the defaults
            // (by skinned / cloth) still apply on load.
            PropertyInfo stainResolution = withRange(property<MeshPartInstance>(
                "StainResolution", "Appearance", PropertyType::Number,
                [](const MeshPartInstance &i) -> PropertyValue { return static_cast<double>(i.stainResolution()); },
                [](MeshPartInstance &i, const PropertyValue &v) {
                    const float texels = asFloat(v);
                    if (!std::isfinite(texels) || texels < 0.0f || texels != std::floor(texels))
                        throw std::invalid_argument("StainResolution must be a whole number of texels");
                    i.setStainResolution(static_cast<uint32_t>(texels));
                }, "px"), 0.0, 4096.0, 16.0);
            stainResolution.authored = [](const Instance &i) {
                return static_cast<const MeshPartInstance &>(i).stainResolutionAuthored();
            };
            info.properties.push_back(std::move(stainResolution));
            PropertyInfo stainAbsorbency = withRange(property<MeshPartInstance>(
                "StainAbsorbency", "Appearance", PropertyType::Number,
                [](const MeshPartInstance &i) -> PropertyValue { return static_cast<double>(i.stainAbsorbency()); },
                [](MeshPartInstance &i, const PropertyValue &v) { i.setStainAbsorbency(asFloat(v)); }),
                0.0, 1.0, 0.01);
            stainAbsorbency.authored = [](const Instance &i) {
                return static_cast<const MeshPartInstance &>(i).stainAbsorbencyAuthored();
            };
            info.properties.push_back(std::move(stainAbsorbency));
            return info;
        }

        ClassInfo cameraClass() {
            ClassInfo info{
                .name = "Camera",
                .base = "PositionalInstance",
                .insertCategory = "Rendering",
                .create = factory<CameraInstance>("Camera"),
                .matches = isA<CameraInstance>(),
            };
            info.properties.push_back(withRange(property<CameraInstance>(
                "FieldOfView", "Camera", PropertyType::Angle,
                [](const CameraInstance &i) -> PropertyValue { return degrees(i.fieldOfViewRadians()); },
                [](CameraInstance &i, const PropertyValue &v) {
                    const float fov = radians(v);
                    if (fov <= 0.0f || fov >= glm::pi<float>())
                        throw std::invalid_argument("FieldOfView must be between 0° and 180°");
                    i.setPerspective(fov, i.nearPlane(), i.farPlane());
                }, "°"), 1.0, 179.0, 0.5));
            info.properties.push_back(withRange(property<CameraInstance>(
                "NearPlane", "Camera", PropertyType::Number,
                [](const CameraInstance &i) -> PropertyValue { return static_cast<double>(i.nearPlane()); },
                [](CameraInstance &i, const PropertyValue &v) {
                    const float nearPlane = asFloat(v);
                    if (nearPlane <= 0.0f || nearPlane >= i.farPlane())
                        throw std::invalid_argument("NearPlane must be above 0 and below FarPlane");
                    i.setPerspective(i.fieldOfViewRadians(), nearPlane, i.farPlane());
                }, "m"), 0.001, 1.0e5, 0.01));
            info.properties.push_back(withRange(property<CameraInstance>(
                "FarPlane", "Camera", PropertyType::Number,
                [](const CameraInstance &i) -> PropertyValue { return static_cast<double>(i.farPlane()); },
                [](CameraInstance &i, const PropertyValue &v) {
                    const float farPlane = asFloat(v);
                    if (farPlane <= i.nearPlane())
                        throw std::invalid_argument("FarPlane must be beyond NearPlane");
                    i.setPerspective(i.fieldOfViewRadians(), i.nearPlane(), farPlane);
                }, "m"), 0.01, 1.0e7, 1.0));
            return info;
        }

        ClassInfo lightClass() {
            ClassInfo info{
                .name = "Light",
                .base = "PositionalInstance",
                .insertCategory = "Rendering",
                .create = factory<LightInstance>("Light"),
                .matches = isA<LightInstance>(),
            };
            info.properties.push_back(withOptions(property<LightInstance>(
                "LightType", "Light", PropertyType::Enum,
                [](const LightInstance &i) -> PropertyValue { return std::string{lightTypeName(i.light().type)}; },
                [](LightInstance &i, const PropertyValue &v) {
                    const auto type = lightTypeFrom(asString(v));
                    editLight(i, [&](types::Light &light) { light.type = type; });
                }), {"Directional", "Point", "Spot"}));
            info.properties.push_back(property<LightInstance>(
                "Color", "Light", PropertyType::Color,
                [](const LightInstance &i) -> PropertyValue { return i.light().color; },
                [](LightInstance &i, const PropertyValue &v) {
                    const glm::vec3 color = glm::clamp(asVector(v), 0.0f, 1.0f);
                    editLight(i, [&](types::Light &light) { light.color = color; });
                }));
            info.properties.push_back(withRange(property<LightInstance>(
                "Intensity", "Light", PropertyType::Number,
                [](const LightInstance &i) -> PropertyValue { return static_cast<double>(i.light().intensity); },
                [](LightInstance &i, const PropertyValue &v) {
                    const float intensity = asFloat(v);
                    requireNonNegative(intensity, "Intensity");
                    editLight(i, [&](types::Light &light) { light.intensity = intensity; });
                }), 0.0, 1000.0, 0.05));
            info.properties.push_back(withRange(property<LightInstance>(
                "Range", "Light", PropertyType::Number,
                [](const LightInstance &i) -> PropertyValue { return static_cast<double>(i.light().range); },
                [](LightInstance &i, const PropertyValue &v) {
                    const float range = asFloat(v);
                    if (range <= 0.0f)
                        throw std::invalid_argument("Range must be greater than 0");
                    editLight(i, [&](types::Light &light) { light.range = range; });
                }, "m"), 0.01, 1.0e5, 0.1));
            const auto coneAngle = [](const std::string_view name, const bool inner) {
                return withRange(property<LightInstance>(
                    name, "Light", PropertyType::Angle,
                    [inner](const LightInstance &i) -> PropertyValue {
                        const float cosine = inner ? i.light().innerConeCos : i.light().outerConeCos;
                        return degrees(std::acos(std::clamp(cosine, -1.0f, 1.0f)));
                    },
                    [inner](LightInstance &i, const PropertyValue &v) {
                        const float angle = radians(v);
                        if (angle <= 0.0f || angle >= glm::half_pi<float>())
                            throw std::invalid_argument("cone angles must be between 0° and 90°");
                        editLight(i, [&](types::Light &light) {
                            (inner ? light.innerConeCos : light.outerConeCos) = std::cos(angle);
                        });
                    }, "°"), 0.1, 89.9, 0.25);
            };
            info.properties.push_back(coneAngle("InnerConeAngle", true));
            info.properties.push_back(coneAngle("OuterConeAngle", false));
            info.properties.push_back(property<LightInstance>(
                "CastsShadows", "Light", PropertyType::Bool,
                [](const LightInstance &i) -> PropertyValue { return i.light().castsShadows; },
                [](LightInstance &i, const PropertyValue &v) {
                    const bool casts = asBool(v);
                    editLight(i, [&](types::Light &light) { light.castsShadows = casts; });
                }));
            info.properties.push_back(withRange(property<LightInstance>(
                "ShadowRadius", "Light", PropertyType::Number,
                [](const LightInstance &i) -> PropertyValue { return static_cast<double>(i.light().shadowRadius); },
                [](LightInstance &i, const PropertyValue &v) {
                    const float radius = asFloat(v);
                    if (radius <= 0.0f)
                        throw std::invalid_argument("ShadowRadius must be greater than 0");
                    editLight(i, [&](types::Light &light) { light.shadowRadius = radius; });
                }, "m"), 0.1, 1.0e4, 0.1));
            return info;
        }

        ClassInfo observerClass() {
            ClassInfo info{.name = "Observer", .base = "Instance", .matches = isA<ObserverInstance>()};
            PropertyInfo camera = property<ObserverInstance>(
                "CurrentCamera", "Data", PropertyType::InstanceRef,
                [](const ObserverInstance &i) -> PropertyValue {
                    return static_cast<Instance *>(i.currentCamera());
                },
                [](ObserverInstance &i, const PropertyValue &v) {
                    Instance *target = asInstance(v);
                    auto *camera = dynamic_cast<CameraInstance *>(target);
                    if (target != nullptr && camera == nullptr)
                        throw std::invalid_argument("CurrentCamera must be a Camera");
                    i.setCurrentCamera(camera);
                });
            camera.referenceClass = "Camera";
            info.properties.push_back(std::move(camera));
            return info;
        }

        ClassInfo worldClass() {
            ClassInfo info{.name = "World", .base = "Instance", .matches = isA<World>()};
            PropertyInfo gravity;
            gravity.name = "Gravity";
            gravity.category = "Physics";
            gravity.type = PropertyType::Vector3;
            gravity.unit = "m/s²";
            gravity.dragSpeed = 0.05;
            gravity.get = [](const Instance &, const PropertyContext &context) -> std::optional<PropertyValue> {
                if (context.simulation == nullptr)
                    return std::nullopt;
                return context.simulation->gravity();
            };
            gravity.set = [](Instance &, const PropertyValue &value, const PropertyContext &context) {
                if (context.simulation == nullptr)
                    throw std::invalid_argument("Gravity needs the simulation");
                context.simulation->setGravity(asVector(value));
            };
            info.properties.push_back(std::move(gravity));
            info.properties.push_back(property<World>(
                "GlobalWind", "Environment", PropertyType::Vector3,
                [](const World &w) -> PropertyValue { return w.globalWind(); },
                [](World &w, const PropertyValue &v) { w.setGlobalWind(asVector(v)); }, "m/s"));
            return info;
        }

        ClassInfo attachmentClass() {
            return {
                .name = "Attachment",
                .base = "PositionalInstance",
                .insertCategory = "Constraints",
                .create = factory<Attachment>("Attachment"),
                .matches = isA<Attachment>(),
            };
        }

        ClassInfo constraintClass() {
            ClassInfo info{.name = "Constraint", .base = "Instance", .matches = isA<Constraint>()};
            for (const bool second : {false, true}) {
                PropertyInfo endpoint = property<Constraint>(
                    second ? "AttachmentB" : "AttachmentA", "Constraint", PropertyType::InstanceRef,
                    [second](const Constraint &c) -> PropertyValue {
                        return static_cast<Instance *>(second ? c.attachmentB() : c.attachmentA());
                    },
                    [second](Constraint &c, const PropertyValue &v) {
                        Instance *target = asInstance(v);
                        auto *attachment = dynamic_cast<Attachment *>(target);
                        if (target != nullptr && attachment == nullptr)
                            throw std::invalid_argument("constraint endpoints must be Attachments");
                        c.setAttachments(second ? c.attachmentA() : attachment,
                                         second ? attachment : c.attachmentB());
                    });
                endpoint.referenceClass = "Attachment";
                info.properties.push_back(std::move(endpoint));
            }
            info.properties.push_back(property<Constraint>(
                "Enabled", "Constraint", PropertyType::Bool,
                [](const Constraint &c) -> PropertyValue { return c.enabled(); },
                [](Constraint &c, const PropertyValue &v) { c.setEnabled(asBool(v)); }));
            info.properties.push_back(property<Constraint>(
                "CollideConnected", "Constraint", PropertyType::Bool,
                [](const Constraint &c) -> PropertyValue { return c.collideConnected(); },
                [](Constraint &c, const PropertyValue &v) { c.setCollideConnected(asBool(v)); }));
            info.properties.push_back(withRange(property<Constraint>(
                "BreakForce", "Constraint", PropertyType::Number,
                [](const Constraint &c) -> PropertyValue { return static_cast<double>(c.breakForce()); },
                [](Constraint &c, const PropertyValue &v) {
                    c.setBreakThresholds(asLimit(v), c.breakTorque());
                }, "N"), 0.0, 1.0e9, 10.0));
            info.properties.push_back(withRange(property<Constraint>(
                "BreakTorque", "Constraint", PropertyType::Number,
                [](const Constraint &c) -> PropertyValue { return static_cast<double>(c.breakTorque()); },
                [](Constraint &c, const PropertyValue &v) {
                    c.setBreakThresholds(c.breakForce(), asLimit(v));
                }, "N·m"), 0.0, 1.0e9, 10.0));
            return info;
        }

        template <typename T>
        ClassInfo constraintSubclass(const std::string_view name) {
            return {
                .name = name,
                .base = "Constraint",
                .insertCategory = "Constraints",
                .create = factory<T>(std::string{name}),
                .matches = isA<T>(),
            };
        }

        ClassInfo weldClass() { return constraintSubclass<WeldConstraint>("WeldConstraint"); }

        ClassInfo ballSocketClass() {
            ClassInfo info = constraintSubclass<BallSocketConstraint>("BallSocketConstraint");
            using B = BallSocketConstraint;
            info.properties.push_back(property<B>(
                "LimitsEnabled", "Limits", PropertyType::Bool,
                [](const B &c) -> PropertyValue { return c.limitsEnabled(); },
                [](B &c, const PropertyValue &v) {
                    c.setLimits(asBool(v), c.maxSwing(), c.lowerTwist(), c.upperTwist());
                }));
            info.properties.push_back(withRange(property<B>(
                "MaxSwing", "Limits", PropertyType::Angle,
                [](const B &c) -> PropertyValue { return degrees(c.maxSwing()); },
                [](B &c, const PropertyValue &v) {
                    c.setLimits(c.limitsEnabled(), radians(v), c.lowerTwist(), c.upperTwist());
                }, "°"), 0.0, 180.0, 0.5));
            info.properties.push_back(withRange(property<B>(
                "LowerTwist", "Limits", PropertyType::Angle,
                [](const B &c) -> PropertyValue { return degrees(c.lowerTwist()); },
                [](B &c, const PropertyValue &v) {
                    c.setLimits(c.limitsEnabled(), c.maxSwing(), radians(v), c.upperTwist());
                }, "°"), -180.0, 180.0, 0.5));
            info.properties.push_back(withRange(property<B>(
                "UpperTwist", "Limits", PropertyType::Angle,
                [](const B &c) -> PropertyValue { return degrees(c.upperTwist()); },
                [](B &c, const PropertyValue &v) {
                    c.setLimits(c.limitsEnabled(), c.maxSwing(), c.lowerTwist(), radians(v));
                }, "°"), -180.0, 180.0, 0.5));
            return info;
        }

        ClassInfo hingeClass() {
            ClassInfo info = constraintSubclass<HingeConstraint>("HingeConstraint");
            using H = HingeConstraint;
            info.properties.push_back(property<H>(
                "LimitsEnabled", "Limits", PropertyType::Bool,
                [](const H &c) -> PropertyValue { return c.limitsEnabled(); },
                [](H &c, const PropertyValue &v) { c.setLimits(asBool(v), c.lowerLimit(), c.upperLimit()); }));
            info.properties.push_back(withRange(property<H>(
                "LowerAngle", "Limits", PropertyType::Angle,
                [](const H &c) -> PropertyValue { return degrees(c.lowerLimit()); },
                [](H &c, const PropertyValue &v) { c.setLimits(c.limitsEnabled(), radians(v), c.upperLimit()); },
                "°"), -180.0, 180.0, 0.5));
            info.properties.push_back(withRange(property<H>(
                "UpperAngle", "Limits", PropertyType::Angle,
                [](const H &c) -> PropertyValue { return degrees(c.upperLimit()); },
                [](H &c, const PropertyValue &v) { c.setLimits(c.limitsEnabled(), c.lowerLimit(), radians(v)); },
                "°"), -180.0, 180.0, 0.5));
            info.properties.push_back(property<H>(
                "MotorEnabled", "Motor", PropertyType::Bool,
                [](const H &c) -> PropertyValue { return c.motorEnabled(); },
                [](H &c, const PropertyValue &v) { c.setMotor(asBool(v), c.motorSpeed(), c.maxTorque()); }));
            info.properties.push_back(withRange(property<H>(
                "MotorSpeed", "Motor", PropertyType::Number,
                [](const H &c) -> PropertyValue { return static_cast<double>(c.motorSpeed()); },
                [](H &c, const PropertyValue &v) { c.setMotor(c.motorEnabled(), asFloat(v), c.maxTorque()); },
                "rad/s"), -1.0e4, 1.0e4, 0.05));
            info.properties.push_back(withRange(property<H>(
                "MotorMaxTorque", "Motor", PropertyType::Number,
                [](const H &c) -> PropertyValue { return static_cast<double>(c.maxTorque()); },
                [](H &c, const PropertyValue &v) {
                    const float torque = asFloat(v);
                    requireNonNegative(torque, "MotorMaxTorque");
                    c.setMotor(c.motorEnabled(), c.motorSpeed(), torque);
                }, "N·m"), 0.0, 1.0e9, 1.0));
            return info;
        }

        ClassInfo springClass() {
            ClassInfo info = constraintSubclass<SpringConstraint>("SpringConstraint");
            using S = SpringConstraint;
            const auto field = [](const std::string_view name, const std::string_view unit,
                                  float (S::*getter)() const, const int index) {
                return withRange(property<S>(
                    name, "Spring", PropertyType::Number,
                    [getter](const S &c) -> PropertyValue { return static_cast<double>((c.*getter)()); },
                    [index](S &c, const PropertyValue &v) {
                        const float value = asFloat(v);
                        requireNonNegative(value, "spring parameters");
                        float parts[4]{c.restLength(), c.stiffness(), c.damping(), c.maxForce()};
                        parts[index] = value;
                        c.setSpring(parts[0], parts[1], parts[2], parts[3]);
                    }, unit), 0.0, 1.0e9, 0.1);
            };
            info.properties.push_back(field("RestLength", "m", &S::restLength, 0));
            info.properties.push_back(field("Stiffness", "N/m", &S::stiffness, 1));
            info.properties.push_back(field("Damping", "N·s/m", &S::damping, 2));
            info.properties.push_back(field("MaxForce", "N", &S::maxForce, 3));
            return info;
        }

        ClassInfo motorClass() {
            ClassInfo info = constraintSubclass<MotorConstraint>("MotorConstraint");
            using M = MotorConstraint;
            info.properties.push_back(property<M>(
                "TargetPosition", "Motor", PropertyType::Vector3,
                [](const M &c) -> PropertyValue { return c.target().position; },
                [](M &c, const PropertyValue &v) {
                    PFrame target = c.target();
                    target.position = asVector(v);
                    c.setTarget(target);
                }, "m"));
            info.properties.push_back(property<M>(
                "TargetOrientation", "Motor", PropertyType::Rotation,
                [](const M &c) -> PropertyValue { return c.target().rotation; },
                [](M &c, const PropertyValue &v) {
                    PFrame target = c.target();
                    target.rotation = asRotation(v);
                    c.setTarget(target);
                }, "°"));
            const auto limit = [](const std::string_view name, const std::string_view unit, const bool torque) {
                return withRange(property<M>(
                    name, "Motor", PropertyType::Number,
                    [torque](const M &c) -> PropertyValue {
                        return static_cast<double>(torque ? c.maxTorque() : c.maxForce());
                    },
                    [torque](M &c, const PropertyValue &v) {
                        const float value = asFloat(v);
                        requireNonNegative(value, "motor limits");
                        c.setLimits(torque ? c.maxForce() : value, torque ? value : c.maxTorque());
                    }, unit), 0.0, 1.0e9, 1.0);
            };
            info.properties.push_back(limit("MaxForce", "N", false));
            info.properties.push_back(limit("MaxTorque", "N·m", true));
            const auto response = [](const std::string_view name, const std::string_view unit, const bool damping) {
                return withRange(property<M>(
                    name, "Motor", PropertyType::Number,
                    [damping](const M &c) -> PropertyValue {
                        return static_cast<double>(damping ? c.damping() : c.stiffness());
                    },
                    [damping](M &c, const PropertyValue &v) {
                        const float value = asFloat(v);
                        requireNonNegative(value, "motor response");
                        c.setResponse(damping ? c.stiffness() : value, damping ? value : c.damping());
                    }, unit), 0.0, 1.0e9, 0.1);
            };
            info.properties.push_back(response("Stiffness", "1/s²", false));
            info.properties.push_back(response("Damping", "1/s", true));
            return info;
        }

        ClassInfo prismaticClass() {
            ClassInfo info = constraintSubclass<PrismaticConstraint>("PrismaticConstraint");
            using P = PrismaticConstraint;
            info.properties.push_back(property<P>(
                "LimitsEnabled", "Limits", PropertyType::Bool,
                [](const P &c) -> PropertyValue { return c.limitsEnabled(); },
                [](P &c, const PropertyValue &v) { c.setLimits(asBool(v), c.lowerLimit(), c.upperLimit()); }));
            info.properties.push_back(property<P>(
                "LowerLimit", "Limits", PropertyType::Number,
                [](const P &c) -> PropertyValue { return static_cast<double>(c.lowerLimit()); },
                [](P &c, const PropertyValue &v) { c.setLimits(c.limitsEnabled(), asFloat(v), c.upperLimit()); },
                "m"));
            info.properties.push_back(property<P>(
                "UpperLimit", "Limits", PropertyType::Number,
                [](const P &c) -> PropertyValue { return static_cast<double>(c.upperLimit()); },
                [](P &c, const PropertyValue &v) { c.setLimits(c.limitsEnabled(), c.lowerLimit(), asFloat(v)); },
                "m"));
            info.properties.push_back(property<P>(
                "MotorEnabled", "Motor", PropertyType::Bool,
                [](const P &c) -> PropertyValue { return c.motorEnabled(); },
                [](P &c, const PropertyValue &v) { c.setMotor(asBool(v), c.motorSpeed(), c.maxForce()); }));
            info.properties.push_back(property<P>(
                "MotorSpeed", "Motor", PropertyType::Number,
                [](const P &c) -> PropertyValue { return static_cast<double>(c.motorSpeed()); },
                [](P &c, const PropertyValue &v) { c.setMotor(c.motorEnabled(), asFloat(v), c.maxForce()); },
                "m/s"));
            info.properties.push_back(withRange(property<P>(
                "MotorMaxForce", "Motor", PropertyType::Number,
                [](const P &c) -> PropertyValue { return static_cast<double>(c.maxForce()); },
                [](P &c, const PropertyValue &v) {
                    const float force = asFloat(v);
                    requireNonNegative(force, "MotorMaxForce");
                    c.setMotor(c.motorEnabled(), c.motorSpeed(), force);
                }, "N"), 0.0, 1.0e9, 1.0));
            return info;
        }

        [[nodiscard]] std::string formatNumber(const double value) {
            std::ostringstream out;
            out << std::setprecision(6) << value;
            return out.str();
        }
    }

    namespace {
        ClassInfo particleEmitterClass() {
            using P = ParticleEmitter;
            ClassInfo info{.name = "ParticleEmitter", .base = "Instance", .insertCategory = "Rendering",
                           .create = factory<P>("ParticleEmitter"), .matches = isA<P>()};
            info.properties.push_back(property<P>("Enabled", "ParticleEmitter", PropertyType::Bool,
                [](const P &i) -> PropertyValue { return i.enabled(); },
                [](P &i, const PropertyValue &v) { i.setEnabled(asBool(v)); }));
            info.properties.push_back(withRange(property<P>("Scale", "ParticleEmitter", PropertyType::Number,
                [](const P &i) -> PropertyValue { return static_cast<double>(i.scale()); },
                [](P &i, const PropertyValue &v) { i.setScale(asFloat(v)); }), 0.01, 100.0, 0.05));
            info.properties.push_back(withRange(property<P>("Speed", "ParticleEmitter", PropertyType::Number,
                [](const P &i) -> PropertyValue { return static_cast<double>(i.speed()); },
                [](P &i, const PropertyValue &v) { i.setSpeed(asFloat(v)); }), 0.0, 10.0, 0.05));
            info.properties.push_back(property<P>("Tint", "ParticleEmitter", PropertyType::Color,
                [](const P &i) -> PropertyValue { return i.tint(); },
                [](P &i, const PropertyValue &v) { i.setTint(asVector(v)); }));
            return info;
        }

        ClassInfo vignetteClass() {
            ClassInfo info{
                .name = "Vignette",
                .base = "Instance",
                .insertCategory = "Rendering",
                .create = factory<VignetteInstance>("Vignette"),
                .matches = isA<VignetteInstance>(),
            };
            const auto number = [](const std::string_view name, auto get, auto set, const double high) {
                return withRange(property<VignetteInstance>(
                    name, "Vignette", PropertyType::Number,
                    [get](const VignetteInstance &i) -> PropertyValue { return static_cast<double>(get(i.vignette())); },
                    [set](VignetteInstance &i, const PropertyValue &v) { set(i, asFloat(v)); }), 0.0, high, 0.01);
            };
            info.properties.push_back(property<VignetteInstance>(
                "Enabled", "Vignette", PropertyType::Bool,
                [](const VignetteInstance &i) -> PropertyValue { return i.enabled(); },
                [](VignetteInstance &i, const PropertyValue &v) { i.setEnabled(asBool(v)); }));
            info.properties.push_back(number("Intensity", [](const render::ScreenVignette &v) { return v.intensity; },
                [](VignetteInstance &i, const float value) { i.setIntensity(value); }, 1.0));
            info.properties.push_back(property<VignetteInstance>(
                "Color", "Vignette", PropertyType::Color,
                [](const VignetteInstance &i) -> PropertyValue { return i.vignette().color; },
                [](VignetteInstance &i, const PropertyValue &v) { i.setColor(asVector(v)); }));
            info.properties.push_back(number("Radius", [](const render::ScreenVignette &v) { return v.radius; },
                [](VignetteInstance &i, const float value) { i.setRadius(value); }, 1.5));
            info.properties.push_back(number("Softness", [](const render::ScreenVignette &v) { return v.softness; },
                [](VignetteInstance &i, const float value) { i.setSoftness(value); }, 2.0));
            info.properties.push_back(number("Blur", [](const render::ScreenVignette &v) { return v.blur; },
                [](VignetteInstance &i, const float value) { i.setBlur(value); }, 1.0));
            return info;
        }

        // Number property with a range, reading and writing through T.
        template <typename T>
        PropertyInfo ranged(const std::string_view name, const std::string_view category,
                            float (T::*get)() const noexcept, void (T::*set)(float),
                            const double low, const double high, const double speed,
                            const std::string_view unit = {}) {
            return withRange(property<T>(
                name, category, PropertyType::Number,
                [get](const T &i) -> PropertyValue { return static_cast<double>((i.*get)()); },
                [set](T &i, const PropertyValue &v) { (i.*set)(asFloat(v)); }, unit), low, high, speed);
        }

        ClassInfo skyClass() {
            using S = SkyInstance;
            ClassInfo info{.name = "Sky", .base = "Instance", .insertCategory = "Environment",
                           .create = factory<S>("Sky"), .matches = isA<S>()};
            info.properties.push_back(ranged<S>("ClockTime", "Time", &S::clockTime, &S::setClockTime, 0, 24, 0.05, "h"));
            info.properties.push_back(ranged<S>("DayLength", "Time", &S::dayLength, &S::setDayLength, 0, 1.0e6, 0.5, "min"));
            info.properties.push_back(ranged<S>("GeographicLatitude", "Time", &S::geographicLatitude,
                                                &S::setGeographicLatitude, -90, 90, 0.5, "°"));
            info.properties.push_back(ranged<S>("DayOfYear", "Time", &S::dayOfYear, &S::setDayOfYear, 1, 366, 1));
            info.properties.push_back(ranged<S>("MoonPhase", "Time", &S::moonPhase, &S::setMoonPhase, 0, 1, 0.01));
            info.properties.push_back(ranged<S>("SunBrightness", "Light", &S::sunBrightness, &S::setSunBrightness, 0, 1.0e4, 0.05));
            info.properties.push_back(ranged<S>("MoonBrightness", "Light", &S::moonBrightness, &S::setMoonBrightness, 0, 1.0e3, 0.01));
            info.properties.push_back(ranged<S>("StarBrightness", "Light", &S::starBrightness, &S::setStarBrightness, 0, 100, 0.05));
            info.properties.push_back(ranged<S>("AmbientIntensity", "Light", &S::ambientIntensity, &S::setAmbientIntensity, 0, 100, 0.05));
            info.properties.push_back(ranged<S>("SunAngularSize", "Appearance", &S::sunAngularSize, &S::setSunAngularSize, 0.05, 20, 0.01, "°"));
            info.properties.push_back(ranged<S>("MoonAngularSize", "Appearance", &S::moonAngularSize, &S::setMoonAngularSize, 0.05, 20, 0.01, "°"));
            info.properties.push_back(ranged<S>("ShadowDistance", "Light", &S::shadowDistance, &S::setShadowDistance, 1, 10000, 1, "m"));
            return info;
        }

        ClassInfo atmosphereClass() {
            using A = AtmosphereInstance;
            ClassInfo info{.name = "Atmosphere", .base = "Instance", .insertCategory = "Environment",
                           .create = factory<A>("Atmosphere"), .matches = isA<A>()};
            info.properties.push_back(ranged<A>("Density", "Air", &A::density, &A::setDensity, 0, 100, 0.01));
            info.properties.push_back(ranged<A>("Haze", "Air", &A::haze, &A::setHaze, 0, 100, 0.01));
            info.properties.push_back(ranged<A>("Glare", "Air", &A::glare, &A::setGlare, 0, 0.99, 0.01));
            info.properties.push_back(ranged<A>("FogDensity", "Fog", &A::fogDensity, &A::setFogDensity, 0, 10, 0.001, "1/m"));
            info.properties.push_back(ranged<A>("FogHeightFalloff", "Fog", &A::fogHeightFalloff, &A::setFogHeightFalloff, 0, 10, 0.001, "1/m"));
            info.properties.push_back(property<A>(
                "FogBaseHeight", "Fog", PropertyType::Number,
                [](const A &i) -> PropertyValue { return static_cast<double>(i.fogBaseHeight()); },
                [](A &i, const PropertyValue &v) { i.setFogBaseHeight(asFloat(v)); }, "m"));
            info.properties.push_back(property<A>(
                "FogColor", "Fog", PropertyType::Color,
                [](const A &i) -> PropertyValue { return i.fogColor(); },
                [](A &i, const PropertyValue &v) { i.setFogColor(asVector(v)); }));
            info.properties.push_back(ranged<A>("LightShafts", "Fog", &A::lightShafts, &A::setLightShafts, 0, 100, 0.05));
            info.properties.push_back(ranged<A>("FogDistance", "Fog", &A::fogDistance, &A::setFogDistance, 1, 10000, 1, "m"));
            info.properties.push_back(ranged<A>("LampGlow", "Fog", &A::lampGlow, &A::setLampGlow, 0, 100, 0.05));
            info.properties.push_back(ranged<A>("Wetness", "Weather", &A::wetness, &A::setWetness, 0, 1, 0.01));
            info.properties.push_back(ranged<A>("Rain", "Weather", &A::rain, &A::setRain, 0, 1, 0.01));
            return info;
        }

        ClassInfo lightProbesClass() {
            using P = LightProbesInstance;
            ClassInfo info{.name = "LightProbes", .base = "Instance", .insertCategory = "Environment",
                           .create = factory<P>("LightProbes"), .matches = isA<P>()};
            info.properties.push_back(property<P>(
                "Enabled", "Probes", PropertyType::Bool,
                [](const P &i) -> PropertyValue { return i.enabled(); },
                [](P &i, const PropertyValue &v) { i.setEnabled(asBool(v)); }));
            info.properties.push_back(ranged<P>("Strength", "Probes", &P::strength, &P::setStrength, 0, 10, 0.01));
            info.properties.push_back(property<P>(
                "Data", "Probes", PropertyType::String,
                [](const P &i) -> PropertyValue { return i.data(); },
                [](P &i, const PropertyValue &v) { i.setData(asString(v)); }));
            return info;
        }

        ClassInfo cloudsClass() {
            using C = CloudsInstance;
            ClassInfo info{.name = "Clouds", .base = "Instance", .insertCategory = "Environment",
                           .create = factory<C>("Clouds"), .matches = isA<C>()};
            info.properties.push_back(property<C>(
                "Enabled", "Clouds", PropertyType::Bool,
                [](const C &i) -> PropertyValue { return i.enabled(); },
                [](C &i, const PropertyValue &v) { i.setEnabled(asBool(v)); }));
            info.properties.push_back(ranged<C>("Cover", "Clouds", &C::cover, &C::setCover, 0, 1, 0.01));
            info.properties.push_back(ranged<C>("Density", "Clouds", &C::density, &C::setDensity, 0, 10, 0.01));
            info.properties.push_back(ranged<C>("Altitude", "Clouds", &C::altitude, &C::setAltitude, 0, 20000, 10, "m"));
            info.properties.push_back(ranged<C>("Thickness", "Clouds", &C::thickness, &C::setThickness, 10, 20000, 10, "m"));
            info.properties.push_back(property<C>(
                "Color", "Clouds", PropertyType::Color,
                [](const C &i) -> PropertyValue { return i.color(); },
                [](C &i, const PropertyValue &v) { i.setColor(asVector(v)); }));
            return info;
        }

        // Whole-number property with a range, stored as an int.
        template <typename T>
        PropertyInfo rangedInt(const std::string_view name, const std::string_view category,
                               int (T::*get)() const noexcept, void (T::*set)(int),
                               const double low, const double high) {
            return withRange(property<T>(
                name, category, PropertyType::Number,
                [get](const T &i) -> PropertyValue { return static_cast<double>((i.*get)()); },
                [set](T &i, const PropertyValue &v) {
                    asFloat(v); // type and finiteness
                    const double value = std::round(std::get<double>(v));
                    if ( value < -2147483648.0 || value > 2147483647.0)
                        throw std::invalid_argument("value out of range");
                    (i.*set)(static_cast<int>(value));
                }), low, high, 1);
        }

        template <typename T>
        PropertyInfo enabledProperty() {
            return property<T>(
                "Enabled", "Effect", PropertyType::Bool,
                [](const T &i) -> PropertyValue { return i.enabled(); },
                [](T &i, const PropertyValue &v) { i.setEnabled(asBool(v)); });
        }

        template <typename T>
        ClassInfo effectClass(const char *name) {
            ClassInfo info{.name = name, .base = "Instance", .insertCategory = "Effects",
                           .create = factory<T>(name), .matches = isA<T>()};
            info.properties.push_back(enabledProperty<T>());
            return info;
        }

        std::vector<ClassInfo> effectClasses() {
            std::vector<ClassInfo> classes;
            {
                using E = BloomEffectInstance;
                ClassInfo info = effectClass<E>("BloomEffect");
                info.properties.push_back(ranged<E>("Intensity", "Effect", &E::intensity, &E::setIntensity, 0, 1, 0.005));
                info.properties.push_back(ranged<E>("Size", "Effect", &E::size, &E::setSize, 0, 1, 0.01));
                classes.push_back(std::move(info));
            }
            {
                using E = ExposureEffectInstance;
                ClassInfo info = effectClass<E>("ExposureEffect");
                info.properties.push_back(property<E>(
                    "AutoExposure", "Effect", PropertyType::Bool,
                    [](const E &i) -> PropertyValue { return i.autoExposure(); },
                    [](E &i, const PropertyValue &v) { i.setAutoExposure(asBool(v)); }));
                info.properties.push_back(ranged<E>("Compensation", "Effect", &E::compensation, &E::setCompensation, -10, 10, 0.05, "EV"));
                info.properties.push_back(ranged<E>("AdaptationSpeed", "Effect", &E::adaptationSpeed, &E::setAdaptationSpeed, 0, 100, 0.05));
                classes.push_back(std::move(info));
            }
            {
                using E = SunRaysEffectInstance;
                ClassInfo info = effectClass<E>("SunRaysEffect");
                info.properties.push_back(ranged<E>("Intensity", "Effect", &E::intensity, &E::setIntensity, 0, 10, 0.01));
                info.properties.push_back(ranged<E>("Spread", "Effect", &E::spread, &E::setSpread, 0, 1, 0.01));
                classes.push_back(std::move(info));
            }
            {
                using E = DepthOfFieldEffectInstance;
                ClassInfo info = effectClass<E>("DepthOfFieldEffect");
                info.properties.push_back(property<E>(
                    "AutoFocus", "Effect", PropertyType::Bool,
                    [](const E &i) -> PropertyValue { return i.autoFocus(); },
                    [](E &i, const PropertyValue &v) { i.setAutoFocus(asBool(v)); }));
                info.properties.push_back(ranged<E>("FocusDistance", "Effect", &E::focusDistance, &E::setFocusDistance, 0.01, 100000, 0.1, "m"));
                info.properties.push_back(ranged<E>("InFocusRadius", "Effect", &E::inFocusRadius, &E::setInFocusRadius, 0, 100000, 0.1, "m"));
                info.properties.push_back(ranged<E>("NearIntensity", "Effect", &E::nearIntensity, &E::setNearIntensity, 0, 1, 0.01));
                info.properties.push_back(ranged<E>("FarIntensity", "Effect", &E::farIntensity, &E::setFarIntensity, 0, 1, 0.01));
                info.properties.push_back(ranged<E>("MaxBlur", "Effect", &E::maxBlur, &E::setMaxBlur, 0, 0.05, 0.001));
                classes.push_back(std::move(info));
            }
            {
                using E = AmbientOcclusionEffectInstance;
                ClassInfo info = effectClass<E>("AmbientOcclusionEffect");
                info.properties.push_back(ranged<E>("Intensity", "Effect", &E::intensity, &E::setIntensity, 0, 2, 0.01));
                info.properties.push_back(ranged<E>("Radius", "Effect", &E::radius, &E::setRadius, 0.05, 10, 0.05, "m"));
                classes.push_back(std::move(info));
            }
            {
                using E = MotionBlurEffectInstance;
                ClassInfo info = effectClass<E>("MotionBlurEffect");
                info.properties.push_back(ranged<E>("Shutter", "Effect", &E::shutter, &E::setShutter, 0, 1, 0.01));
                classes.push_back(std::move(info));
            }
            {
                using E = FilmEffectInstance;
                ClassInfo info = effectClass<E>("FilmEffect");
                info.properties.push_back(ranged<E>("Strength", "Effect", &E::strength, &E::setStrength, 0, 1, 0.01));
                info.properties.push_back(ranged<E>("Contrast", "Effect", &E::contrast, &E::setContrast, 0.5, 2, 0.01));
                info.properties.push_back(ranged<E>("Saturation", "Effect", &E::saturation, &E::setSaturation, 0, 2, 0.01));
                info.properties.push_back(ranged<E>("Warmth", "Effect", &E::warmth, &E::setWarmth, -1, 1, 0.01));
                info.properties.push_back(ranged<E>("Grain", "Effect", &E::grain, &E::setGrain, 0, 1, 0.01));
                classes.push_back(std::move(info));
            }
            return classes;
        }

        ClassInfo terrainClass() {
            using T = TerrainInstance;
            ClassInfo info{.name = "Terrain", .base = "Instance", .insertCategory = "Environment",
                           .create = factory<T>("Terrain"), .matches = isA<T>()};
            info.properties.push_back(ranged<T>("Size", "Shape", &T::size, &T::setSize, 16, 65536, 8, "m"));
            info.properties.push_back(rangedInt<T>("Resolution", "Shape", &T::resolution, &T::setResolution, 65, 2049));
            info.properties.push_back(ranged<T>("Height", "Shape", &T::height, &T::setHeight, 0, 10000, 1, "m"));
            info.properties.push_back(ranged<T>("HillScale", "Shape", &T::hillScale, &T::setHillScale, 1, 100000, 5, "m"));
            info.properties.push_back(rangedInt<T>("Seed", "Shape", &T::seed, &T::setSeed, -2147483648.0, 2147483647.0));
            info.properties.push_back(ranged<T>("FlatRadius", "Shape", &T::flatRadius, &T::setFlatRadius, 0, 100000, 1, "m"));
            info.properties.push_back(ranged<T>("Ruggedness", "Shape", &T::ruggedness, &T::setRuggedness, 0, 1, 0.01));
            // One material per surface layer role (TerrainSurface, same order).
            // PropertyInfo keeps a view of the name: these must be literals.
            static constexpr std::array<std::string_view, TerrainSurface::kLayers> kLayerProperties{
                "GrassMaterial", "DryGrassMaterial", "DirtMaterial", "DampMaterial",
                "ScreeMaterial", "RockMaterial", "CliffMaterial", "PeakMaterial"};
            for (std::uint32_t role = 0; role < TerrainSurface::kLayers; ++role) {
                info.properties.push_back(property<T>(
                    kLayerProperties[role], "Surface", PropertyType::String,
                    [role](const T &i) -> PropertyValue { return i.layerMaterial(role); },
                    [role](T &i, const PropertyValue &v) { i.setLayerMaterial(role, asString(v)); }));
            }
            info.properties.push_back(ranged<T>("RockAngle", "Surface", &T::rockAngle, &T::setRockAngle, 5, 85, 0.5, "°"));
            info.properties.push_back(ranged<T>("CliffAngle", "Surface", &T::cliffAngle, &T::setCliffAngle, 5, 89, 0.5, "°"));
            info.properties.push_back(ranged<T>("PeakLine", "Surface", &T::peakLine, &T::setPeakLine, 0, 1, 0.01));
            return info;
        }

        ClassInfo forestClass() {
            using F = ForestInstance;
            ClassInfo info{.name = "Forest", .base = "Instance", .insertCategory = "Environment",
                           .create = factory<F>("Forest"), .matches = isA<F>()};
            info.properties.push_back(property<F>(
                "TreeAsset", "Trees", PropertyType::String,
                [](const F &i) -> PropertyValue { return i.treeAsset(); },
                [](F &i, const PropertyValue &v) { i.setTreeAsset(asString(v)); }));
            info.properties.push_back(rangedInt<F>("Count", "Trees", &F::count, &F::setCount, 0, 500000));
            info.properties.push_back(rangedInt<F>("Seed", "Trees", &F::seed, &F::setSeed, -2147483648.0, 2147483647.0));
            info.properties.push_back(ranged<F>("MinScale", "Trees", &F::minScale, &F::setMinScale, 0.01, 100, 0.01));
            info.properties.push_back(ranged<F>("MaxScale", "Trees", &F::maxScale, &F::setMaxScale, 0.01, 100, 0.01));
            info.properties.push_back(ranged<F>("MaxSlope", "Trees", &F::maxSlope, &F::setMaxSlope, 0, 90, 0.5, "°"));
            info.properties.push_back(ranged<F>("ClearRadius", "Trees", &F::clearRadius, &F::setClearRadius, 0, 100000, 1, "m"));
            info.properties.push_back(ranged<F>("Lod1Distance", "Detail", &F::lod1Distance, &F::setLod1Distance, 0, 100000, 1, "m"));
            info.properties.push_back(ranged<F>("Lod2Distance", "Detail", &F::lod2Distance, &F::setLod2Distance, 0, 100000, 1, "m"));
            info.properties.push_back(ranged<F>("BillboardDistance", "Detail", &F::billboardDistance, &F::setBillboardDistance, 0, 100000, 1, "m"));
            info.properties.push_back(ranged<F>("DrawDistance", "Detail", &F::drawDistance, &F::setDrawDistance, 0, 100000, 5, "m"));
            info.properties.push_back(ranged<F>("WindSway", "Wind", &F::windSway, &F::setWindSway, 0, 10, 0.005));
            info.properties.push_back(ranged<F>("LeafFlutter", "Wind", &F::leafFlutter, &F::setLeafFlutter, 0, 10, 0.005));
            return info;
        }

        ClassInfo grassClass() {
            using G = GrassInstance;
            ClassInfo info{.name = "Grass", .base = "Instance", .insertCategory = "Environment",
                           .create = factory<G>("Grass"), .matches = isA<G>()};
            info.properties.push_back(ranged<G>("Density", "Grass", &G::density, &G::setDensity, 0, 80, 0.1, "1/m²"));
            info.properties.push_back(ranged<G>("Radius", "Grass", &G::radius, &G::setRadius, 1, 200, 1, "m"));
            info.properties.push_back(ranged<G>("Flowers", "Grass", &G::flowers, &G::setFlowers, 0, 1, 0.01));
            info.properties.push_back(rangedInt<G>("Seed", "Grass", &G::seed, &G::setSeed, -2147483648.0, 2147483647.0));
            info.properties.push_back(ranged<G>("BladeHeight", "Grass", &G::bladeHeight, &G::setBladeHeight, 0.01, 10, 0.01, "m"));
            info.properties.push_back(property<G>(
                "Color", "Grass", PropertyType::Color,
                [](const G &i) -> PropertyValue { return i.color(); },
                [](G &i, const PropertyValue &v) { i.setColor(asVector(v)); }));
            info.properties.push_back(ranged<G>("MaxSlope", "Grass", &G::maxSlope, &G::setMaxSlope, 0, 90, 0.5, "°"));
            info.properties.push_back(ranged<G>("WindSway", "Wind", &G::windSway, &G::setWindSway, 0, 10, 0.005));
            return info;
        }

        ClassInfo fluidMaterialClass() {
            using M = FluidMaterialInstance;
            ClassInfo info{.name = "FluidMaterial", .base = "Instance", .insertCategory = "Environment",
                           .create = factory<M>("FluidMaterial"), .matches = isA<M>()};
            // First, so a saved Custom material's own values are set after it.
            info.properties.push_back(withOptions(property<M>(
                "Preset", "FluidMaterial", PropertyType::Enum,
                [](const M &i) -> PropertyValue { return i.preset(); },
                [](M &i, const PropertyValue &v) { i.setPreset(asString(v)); }),
                {std::begin(M::kPresets), std::end(M::kPresets)}));
            info.properties.push_back(ranged<M>("Density", "Physics", &M::density, &M::setDensity, 1, 4000, 1, "kg/m^3"));
            info.properties.push_back(ranged<M>("Viscosity", "Physics", &M::viscosity, &M::setViscosity, 0, 1000, 0.001, "Pa*s"));
            info.properties.push_back(ranged<M>("YieldStress", "Physics", &M::yieldStress, &M::setYieldStress, 0, 1.0e5, 1, "Pa"));
            info.properties.push_back(ranged<M>("Elasticity", "Physics", &M::elasticity, &M::setElasticity, 0, 1.0e6, 10, "Pa"));
            info.properties.push_back(ranged<M>("SurfaceTension", "Physics", &M::surfaceTension, &M::setSurfaceTension,
                                                0, 1, 0.001, "N/m"));
            info.properties.push_back(property<M>(
                "Color", "Look", PropertyType::Color,
                [](const M &i) -> PropertyValue { return i.color(); },
                [](M &i, const PropertyValue &v) { i.setColor(asVector(v)); }));
            info.properties.push_back(ranged<M>("Absorption", "Look", &M::absorption, &M::setAbsorption, 0, 10000, 0.5, "1/m"));
            info.properties.push_back(ranged<M>("Opacity", "Look", &M::opacity, &M::setOpacity, 0, 1, 0.01));
            info.properties.push_back(ranged<M>("IndexOfRefraction", "Look", &M::indexOfRefraction,
                                                &M::setIndexOfRefraction, 1, 2.5, 0.01));
            info.properties.push_back(ranged<M>("Roughness", "Look", &M::roughness, &M::setRoughness, 0, 1, 0.01));
            return info;
        }

        ClassInfo waterBodyClass() {
            using W = WaterBodyInstance;
            ClassInfo info{.name = "WaterBody", .base = "Instance", .insertCategory = "Environment",
                           .create = factory<W>("WaterBody"), .matches = isA<W>()};
            PropertyInfo position = property<W>(
                "Position", "Transform", PropertyType::Vector3,
                [](const W &i) -> PropertyValue { return i.position(); },
                [](W &i, const PropertyValue &v) { i.setPosition(asVector(v)); });
            info.properties.push_back(std::move(position));
            PropertyInfo size = property<W>(
                "Size", "Transform", PropertyType::Vector3,
                [](const W &i) -> PropertyValue { return i.size(); },
                [](W &i, const PropertyValue &v) { i.setSize(asVector(v)); });
            info.properties.push_back(std::move(size));
            PropertyInfo material = property<W>(
                "Material", "Water", PropertyType::InstanceRef,
                [](const W &i) -> PropertyValue { return static_cast<Instance *>(i.material()); },
                [](W &i, const PropertyValue &v) {
                    Instance *target = asInstance(v);
                    auto *fluidMaterial = dynamic_cast<FluidMaterialInstance *>(target);
                    if (target != nullptr && fluidMaterial == nullptr)
                        throw std::invalid_argument("Material must be a FluidMaterial");
                    i.setMaterial(fluidMaterial);
                });
            material.referenceClass = "FluidMaterial";
            info.properties.push_back(std::move(material));
            PropertyInfo current = property<W>(
                "Current", "Water", PropertyType::Vector3,
                [](const W &i) -> PropertyValue { return i.current(); },
                [](W &i, const PropertyValue &v) { i.setCurrent(asVector(v)); });
            info.properties.push_back(std::move(current));
            info.properties.push_back(ranged<W>("WindSpeed", "Waves", &W::windSpeed, &W::setWindSpeed, 0, 60, 0.5, "m/s"));
            info.properties.push_back(ranged<W>("WindDirection", "Waves", &W::windDirection, &W::setWindDirection,
                                                -360, 360, 1, "deg"));
            info.properties.push_back(ranged<W>("Fetch", "Waves", &W::fetch, &W::setFetch, 100, 1000000, 100, "m"));
            info.properties.push_back(ranged<W>("WaveScale", "Waves", &W::waveScale, &W::setWaveScale, 0, 10, 0.05));
            info.properties.push_back(rangedInt<W>("Seed", "Waves", &W::seed, &W::setSeed, 0, 1000000));
            info.properties.push_back(property<W>(
                "Flow", "Flow", PropertyType::Bool,
                [](const W &i) -> PropertyValue { return i.flow(); },
                [](W &i, const PropertyValue &v) { i.setFlow(asBool(v)); }));
            info.properties.push_back(property<W>(
                "UseTerrain", "Flow", PropertyType::Bool,
                [](const W &i) -> PropertyValue { return i.useTerrain(); },
                [](W &i, const PropertyValue &v) { i.setUseTerrain(asBool(v)); }));
            info.properties.push_back(ranged<W>("CellSize", "Flow", &W::cellSize, &W::setCellSize, 0.1, 100, 0.1, "m"));
            info.properties.push_back(ranged<W>("FlowRate", "Flow", &W::flowRate, &W::setFlowRate, 0, 1000000, 1, "m^3/s"));
            info.properties.push_back(ranged<W>("BedSlope", "Flow", &W::bedSlope, &W::setBedSlope, 0, 0.5, 0.0005));
            info.properties.push_back(ranged<W>("Roughness", "Flow", &W::roughness, &W::setRoughness, 0, 0.2, 0.005));
            return info;
        }

        ClassInfo fluidClass() {
            using F = FluidInstance;
            ClassInfo info{.name = "Fluid", .base = "Instance", .insertCategory = "Environment",
                           .create = factory<F>("Fluid"), .matches = isA<F>()};
            PropertyInfo material = property<F>(
                "Material", "Fluid", PropertyType::InstanceRef,
                [](const F &i) -> PropertyValue { return static_cast<Instance *>(i.material()); },
                [](F &i, const PropertyValue &v) {
                    Instance *target = asInstance(v);
                    auto *fluidMaterial = dynamic_cast<FluidMaterialInstance *>(target);
                    if (target != nullptr && fluidMaterial == nullptr)
                        throw std::invalid_argument("Material must be a FluidMaterial");
                    i.setMaterial(fluidMaterial);
                });
            material.referenceClass = "FluidMaterial";
            info.properties.push_back(std::move(material));
            info.properties.push_back(ranged<F>("ParticleSize", "Fluid", &F::particleSize, &F::setParticleSize,
                                                0.001, 0.1, 0.0005, "m"));
            info.properties.push_back(rangedInt<F>("MaxParticles", "Fluid", &F::maxParticles, &F::setMaxParticles, 0,
                                                   F::kMaxParticlesLimit));
            info.properties.push_back(ranged<F>("Lifetime", "Fluid", &F::lifetime, &F::setLifetime, 0, 1.0e6, 0.1, "s"));
            info.properties.push_back(property<F>(
                "SprayBreakup", "Fluid", PropertyType::Bool,
                [](const F &i) -> PropertyValue { return i.sprayBreakup(); },
                [](F &i, const PropertyValue &v) { i.setSprayBreakup(asBool(v)); }));
            info.properties.push_back(property<F>(
                "Threads", "Fluid", PropertyType::Bool,
                [](const F &i) -> PropertyValue { return i.threadsEnabled(); },
                [](F &i, const PropertyValue &v) { i.setThreadsEnabled(asBool(v)); }));
            info.properties.push_back(property<F>(
                "CastShadows", "Look", PropertyType::Bool,
                [](const F &i) -> PropertyValue { return i.castShadows(); },
                [](F &i, const PropertyValue &v) { i.setCastShadows(asBool(v)); }));
            info.properties.push_back(ranged<F>("ShutterTime", "Look", &F::shutterTime, &F::setShutterTime, 0, 0.5, 0.001, "s"));
            info.properties.push_back(ranged<F>("MaxStretch", "Look", &F::maxStretch, &F::setMaxStretch, 1, 24, 0.5));
            info.properties.push_back(property<F>(
                "Stains", "Stains", PropertyType::Bool,
                [](const F &i) -> PropertyValue { return i.stainsEnabled(); },
                [](F &i, const PropertyValue &v) { i.setStainsEnabled(asBool(v)); }));
            return info;
        }

        ClassInfo modelClass() {
            ClassInfo info{
                .name = "Model",
                .base = "Instance",
                .insertCategory = "Basic",
                .create = factory<ModelInstance>("Model"),
                .matches = isA<ModelInstance>(),
            };
            PropertyInfo primary = property<ModelInstance>(
                "PrimaryPart", "Data", PropertyType::InstanceRef,
                [](const ModelInstance &i) -> PropertyValue { return static_cast<Instance *>(i.primaryPart()); },
                [](ModelInstance &i, const PropertyValue &v) {
                    Instance *target = asInstance(v);
                    auto *part = dynamic_cast<BasePart *>(target);
                    if (target != nullptr && part == nullptr)
                        throw std::invalid_argument("PrimaryPart must be a BasePart");
                    i.setPrimaryPart(part);
                });
            primary.referenceClass = "BasePart";
            info.properties.push_back(std::move(primary));
            // The stored pivot; with a PrimaryPart the part's frame is used.
            info.properties.push_back(property<ModelInstance>(
                "PivotPosition", "Pivot", PropertyType::Vector3,
                [](const ModelInstance &i) -> PropertyValue { return i.worldPivot().position; },
                [](ModelInstance &i, const PropertyValue &v) {
                    PFrame pivot = i.worldPivot();
                    pivot.position = asVector(v);
                    i.setWorldPivot(pivot);
                }, "m"));
            info.properties.push_back(property<ModelInstance>(
                "PivotOrientation", "Pivot", PropertyType::Rotation,
                [](const ModelInstance &i) -> PropertyValue { return i.worldPivot().rotation; },
                [](ModelInstance &i, const PropertyValue &v) {
                    PFrame pivot = i.worldPivot();
                    pivot.rotation = asRotation(v);
                    i.setWorldPivot(pivot);
                }, "°"));
            return info;
        }

        template <typename T>
        ClassInfo guiClass(const std::string_view name) {
            return {.name = name, .base = "GuiObject", .insertCategory = "UI",
                    .create = factory<T>(std::string{name}), .matches = isA<T>()};
        }

        ClassInfo screenGuiClass() {
            ClassInfo info{.name = "ScreenGui", .base = "Instance", .insertCategory = "UI",
                           .create = factory<ScreenGui>("ScreenGui"), .matches = isA<ScreenGui>()};
            info.properties.push_back(property<ScreenGui>("Enabled", "UI", PropertyType::Bool,
                [](const ScreenGui &i) -> PropertyValue { return i.enabled(); },
                [](ScreenGui &i, const PropertyValue &v) { i.setEnabled(asBool(v)); }));
            info.properties.push_back(property<ScreenGui>("ResetOnLoad", "UI", PropertyType::Bool,
                [](const ScreenGui &i) -> PropertyValue { return i.resetOnLoad(); },
                [](ScreenGui &i, const PropertyValue &v) { i.setResetOnLoad(asBool(v)); }));
            info.properties.push_back(withRange(property<ScreenGui>("DisplayOrder", "UI", PropertyType::Number,
                [](const ScreenGui &i) -> PropertyValue { return static_cast<double>(i.displayOrder()); },
                [](ScreenGui &i, const PropertyValue &v) {
                    const float value = asFloat(v);
                    if (value < -100000 || value > 100000 || std::trunc(value) != value)
                        throw std::invalid_argument("DisplayOrder must be a whole number from -100000 to 100000");
                    i.setDisplayOrder(static_cast<int>(value));
                }), -100000, 100000, 1));
            return info;
        }

        ClassInfo guiObjectClass() {
            ClassInfo info{.name = "GuiObject", .base = "Instance", .matches = isA<GuiObject>()};
            const auto pack = [](ui::UDim2 v) { return glm::vec4{v.x.scale, v.x.offset, v.y.scale, v.y.offset}; };
            const auto unpack = [](const PropertyValue &v) {
                const auto *p = std::get_if<glm::vec4>(&v);
                if (!p) throw std::invalid_argument("expected UDim2");
                return ui::UDim2{{p->x, p->y}, {p->z, p->w}};
            };
            info.properties.push_back(property<GuiObject>("Position", "Layout", PropertyType::UDim2,
                [pack](const GuiObject &i) -> PropertyValue { return pack(i.position()); },
                [unpack](GuiObject &i, const PropertyValue &v) { i.setPosition(unpack(v)); }));
            info.properties.push_back(property<GuiObject>("Size", "Layout", PropertyType::UDim2,
                [pack](const GuiObject &i) -> PropertyValue { return pack(i.size()); },
                [unpack](GuiObject &i, const PropertyValue &v) { i.setSize(unpack(v)); }));
            info.properties.push_back(property<GuiObject>("AnchorPoint", "Layout", PropertyType::Vector2,
                [](const GuiObject &i) -> PropertyValue { return i.anchorPoint(); },
                [](GuiObject &i, const PropertyValue &v) {
                    const auto *p = std::get_if<glm::vec2>(&v);
                    if (!p) throw std::invalid_argument("expected Vector2");
                    i.setAnchorPoint(*p);
                }));
            info.properties.push_back(ranged<GuiObject>("Rotation", "Layout", &GuiObject::rotation,
                                                        &GuiObject::setRotation, -360, 360, 1, "deg"));
            info.properties.push_back(property<GuiObject>("Visible", "Layout", PropertyType::Bool,
                [](const GuiObject &i) -> PropertyValue { return i.visible(); },
                [](GuiObject &i, const PropertyValue &v) { i.setVisible(asBool(v)); }));
            info.properties.push_back(property<GuiObject>("Active", "Input", PropertyType::Bool,
                [](const GuiObject &i) -> PropertyValue { return i.active(); },
                [](GuiObject &i, const PropertyValue &v) { i.setActive(asBool(v)); }));
            auto text = property<GuiObject>("Text", "Content", PropertyType::String,
                [](const GuiObject &i) -> PropertyValue { return i.text(); },
                [](GuiObject &i, const PropertyValue &v) {
                    if (!i.hasText()) throw std::invalid_argument("Text requires a text object");
                    i.setText(asString(v));
                });
            text.authored = [](const Instance &i) { return static_cast<const GuiObject &>(i).hasText(); };
            info.properties.push_back(std::move(text));
            auto image = property<GuiObject>("Image", "Content", PropertyType::String,
                [](const GuiObject &i) -> PropertyValue { return i.image(); },
                [](GuiObject &i, const PropertyValue &v) {
                    if (!i.hasImage()) throw std::invalid_argument("Image requires an image object");
                    i.setImage(asString(v));
                });
            image.authored = [](const Instance &i) { return static_cast<const GuiObject &>(i).hasImage(); };
            info.properties.push_back(std::move(image));
            auto font = property<GuiObject>("Font", "Appearance", PropertyType::String,
                [](const GuiObject &i) -> PropertyValue {
                    if (i.hasInlineStyle(StyleProp::Font))
                        return std::get<std::string>(i.styleSlot(StyleProp::Font).inlineValue);
                    return i.font();
                },
                [](GuiObject &i, const PropertyValue &v) { i.setInlineStyle(StyleProp::Font, asString(v)); });
            font.authored = [](const Instance &i) { return static_cast<const GuiObject &>(i).hasInlineStyle(StyleProp::Font); };
            info.properties.push_back(std::move(font));
            for (const StyleProp style : {StyleProp::BackgroundColor3, StyleProp::BackgroundTransparency,
                                          StyleProp::TextColor3, StyleProp::TextTransparency, StyleProp::TextSize,
                                          StyleProp::ImageColor3, StyleProp::ImageTransparency, StyleProp::Opacity}) {
                const StylePropInfo &slot = stylePropInfo(style);
                const bool color = slot.kind == StyleKind::Color;
                auto prop = property<GuiObject>(slot.name, "Appearance", color ? PropertyType::Color : PropertyType::Number,
                    [style, color](const GuiObject &i) -> PropertyValue {
                        if (i.hasInlineStyle(style)) {
                            const auto &value = i.styleSlot(style).inlineValue;
                            if (color) return std::get<glm::vec3>(value);
                            return std::get<double>(value);
                        }
                        if (color) return i.styleColor(style);
                        return i.styleNumber(style);
                    },
                    [style, color](GuiObject &i, const PropertyValue &v) {
                        if (color) i.setInlineStyle(style, asVector(v));
                        else i.setInlineStyle(style, static_cast<double>(asFloat(v)));
                    });
                prop.authored = [style](const Instance &i) { return static_cast<const GuiObject &>(i).hasInlineStyle(style); };
                info.properties.push_back(std::move(prop));
            }
            return info;
        }

        ClassInfo animatorClass() {
            ClassInfo info{
                .name = "Animator",
                .base = "Instance",
                .insertCategory = "Animation",
                .create = factory<AnimatorInstance>("Animator"),
                .matches = isA<AnimatorInstance>(),
            };
            info.properties.push_back(property<AnimatorInstance>(
                "ClipRotation", "Animation", PropertyType::Rotation,
                [](const AnimatorInstance &i) -> PropertyValue { return i.clipRotation(); },
                [](AnimatorInstance &i, const PropertyValue &v) { i.setClipRotation(asRotation(v)); }, "°"));
            return info;
        }

        ClassInfo motionMatcherClass() {
            ClassInfo info{
                .name = "MotionMatcher",
                .base = "Instance",
                .insertCategory = "Animation",
                .create = factory<MotionMatcherInstance>("MotionMatcher"),
                .matches = isA<MotionMatcherInstance>(),
            };
            info.properties.push_back(property<MotionMatcherInstance>(
                "Enabled", "Animation", PropertyType::Bool,
                [](const MotionMatcherInstance &i) -> PropertyValue { return i.enabled(); },
                [](MotionMatcherInstance &i, const PropertyValue &v) { i.setEnabled(asBool(v)); }));
            info.properties.push_back(withRange(property<MotionMatcherInstance>(
                "SearchInterval", "Animation", PropertyType::Number,
                [](const MotionMatcherInstance &i) -> PropertyValue { return static_cast<double>(i.searchInterval()); },
                [](MotionMatcherInstance &i, const PropertyValue &v) { i.setSearchInterval(asFloat(v)); }, "s"),
                0.016, 1.0, 0.005));
            info.properties.push_back(withRange(property<MotionMatcherInstance>(
                "BlendHalfLife", "Animation", PropertyType::Number,
                [](const MotionMatcherInstance &i) -> PropertyValue { return static_cast<double>(i.blendHalfLife()); },
                [](MotionMatcherInstance &i, const PropertyValue &v) { i.setBlendHalfLife(asFloat(v)); }, "s"),
                0.01, 1.0, 0.005));
            info.properties.push_back(withRange(property<MotionMatcherInstance>(
                "PlaybackSpeed", "Animation", PropertyType::Number,
                [](const MotionMatcherInstance &i) -> PropertyValue { return static_cast<double>(i.playbackSpeed()); },
                [](MotionMatcherInstance &i, const PropertyValue &v) { i.setPlaybackSpeed(asFloat(v)); }),
                0.0, 4.0, 0.01));
            return info;
        }

        ClassInfo soundClass() {
            ClassInfo info{
                .name = "Sound",
                .base = "Instance",
                .insertCategory = "Audio",
                .create = factory<SoundInstance>("Sound"),
                .matches = isA<SoundInstance>(),
            };
            info.properties.push_back(property<SoundInstance>(
                "SoundAsset", "Audio", PropertyType::String,
                [](const SoundInstance &i) -> PropertyValue { return i.soundAsset(); },
                [](SoundInstance &i, const PropertyValue &v) { i.setSoundAsset(asString(v)); }));
            info.properties.push_back(withRange(property<SoundInstance>(
                "Volume", "Audio", PropertyType::Number,
                [](const SoundInstance &i) -> PropertyValue { return static_cast<double>(i.volume()); },
                [](SoundInstance &i, const PropertyValue &v) { i.setVolume(asFloat(v)); }), 0.0, 10.0, 0.01));
            info.properties.push_back(withRange(property<SoundInstance>(
                "Pitch", "Audio", PropertyType::Number,
                [](const SoundInstance &i) -> PropertyValue { return static_cast<double>(i.pitch()); },
                [](SoundInstance &i, const PropertyValue &v) { i.setPitch(asFloat(v)); }), 0.1, 8.0, 0.01));
            info.properties.push_back(property<SoundInstance>(
                "Looped", "Audio", PropertyType::Bool,
                [](const SoundInstance &i) -> PropertyValue { return i.looped(); },
                [](SoundInstance &i, const PropertyValue &v) { i.setLooped(asBool(v)); }));
            info.properties.push_back(property<SoundInstance>(
                "Group", "Audio", PropertyType::String,
                [](const SoundInstance &i) -> PropertyValue { return i.group(); },
                [](SoundInstance &i, const PropertyValue &v) { i.setGroup(asString(v)); }));
            info.properties.push_back(property<SoundInstance>(
                "AffectedByTimeScale", "Audio", PropertyType::Bool,
                [](const SoundInstance &i) -> PropertyValue { return i.affectedByTimeScale(); },
                [](SoundInstance &i, const PropertyValue &v) { i.setAffectedByTimeScale(asBool(v)); }));
            info.properties.push_back(property<SoundInstance>(
                "Autoplay", "Audio", PropertyType::Bool,
                [](const SoundInstance &i) -> PropertyValue { return i.autoplay(); },
                [](SoundInstance &i, const PropertyValue &v) { i.setAutoplay(asBool(v)); }));
            info.properties.push_back(withRange(property<SoundInstance>(
                "RollOffMinDistance", "Audio", PropertyType::Number,
                [](const SoundInstance &i) -> PropertyValue { return static_cast<double>(i.rollOffMinDistance()); },
                [](SoundInstance &i, const PropertyValue &v) { i.setRollOffMinDistance(asFloat(v)); },
                "m"), 0.0, 1.0e5, 0.1));
            info.properties.push_back(withRange(property<SoundInstance>(
                "RollOffMaxDistance", "Audio", PropertyType::Number,
                [](const SoundInstance &i) -> PropertyValue { return static_cast<double>(i.rollOffMaxDistance()); },
                [](SoundInstance &i, const PropertyValue &v) { i.setRollOffMaxDistance(asFloat(v)); },
                "m"), 0.0, 1.0e5, 0.1));
            // Live playback state: shown while the game runs, never saved.
            info.properties.push_back(runtimeOnly(property<SoundInstance>(
                "Playing", "Audio", PropertyType::Bool,
                [](const SoundInstance &i) -> PropertyValue { return i.playing(); },
                nullptr)));
            info.properties.push_back(runtimeOnly(withRange(property<SoundInstance>(
                "TimePosition", "Audio", PropertyType::Number,
                [](const SoundInstance &i) -> PropertyValue { return static_cast<double>(i.timePosition()); },
                [](SoundInstance &i, const PropertyValue &v) { i.setTimePosition(asFloat(v)); },
                "s"), 0.0, 1.0e7, 0.05)));
            return info;
        }
    }

    Registry::Registry() {
        // Most-derived first: classOf returns the first match.
        classes_.push_back(worldClass());
        classes_.push_back(observerClass());
        classes_.push_back(cameraClass());
        classes_.push_back(lightClass());
        classes_.push_back(soundClass());
        classes_.push_back(screenGuiClass());
        classes_.push_back(guiClass<Frame>("Frame"));
        classes_.push_back(guiClass<TextLabel>("TextLabel"));
        classes_.push_back(guiClass<TextButton>("TextButton"));
        classes_.push_back(guiClass<TextBox>("TextBox"));
        classes_.push_back(guiClass<ImageLabel>("ImageLabel"));
        classes_.push_back(guiClass<ImageButton>("ImageButton"));
        classes_.push_back(guiClass<ScrollingFrame>("ScrollingFrame"));
        classes_.push_back(guiObjectClass());
        classes_.push_back(animatorClass());
        classes_.push_back(motionMatcherClass());
        classes_.push_back(modelClass());
        classes_.push_back(skyClass());
        classes_.push_back(atmosphereClass());
        classes_.push_back(cloudsClass());
        classes_.push_back(lightProbesClass());
        classes_.push_back(terrainClass());
        classes_.push_back(forestClass());
        classes_.push_back(grassClass());
        classes_.push_back(fluidMaterialClass());
        classes_.push_back(fluidClass());
        classes_.push_back(waterBodyClass());
        for (ClassInfo &effect : effectClasses())
            classes_.push_back(std::move(effect));
        classes_.push_back(vignetteClass());
        classes_.push_back(particleEmitterClass());
        classes_.push_back(attachmentClass());
        classes_.push_back(weldClass());
        classes_.push_back(ballSocketClass());
        classes_.push_back(hingeClass());
        classes_.push_back(springClass());
        classes_.push_back(motorClass());
        classes_.push_back(prismaticClass());
        classes_.push_back(constraintClass());
        classes_.push_back(partClass());
        classes_.push_back(meshPartClass());
        classes_.push_back(basePartClass());
        classes_.push_back(physicalClass());
        classes_.push_back(positionalClass());
        classes_.push_back(instanceClass());

        for (std::size_t index = 0; index < classes_.size(); ++index)
            classByName_.emplace(classes_[index].name, index); // the first class of a name wins
        chainProperties_.resize(classes_.size());
        propertyByName_.resize(classes_.size());
        for (std::size_t index = 0; index < classes_.size(); ++index) {
            std::vector<const ClassInfo *> chain;
            for (const ClassInfo *info = &classes_[index]; info != nullptr;
                 info = info->base.empty() ? nullptr : find(info->base))
                chain.push_back(info);
            for (auto it = chain.rbegin(); it != chain.rend(); ++it)
                for (const PropertyInfo &property : (*it)->properties) {
                    chainProperties_[index].push_back(&property);
                    propertyByName_[index].emplace(property.name, &property); // first (base-most) match
                }
        }
    }

    const Registry &Registry::instance() {
        static const Registry registry;
        return registry;
    }

    const ClassInfo *Registry::classOf(const Instance &instance) const {
        // Asked for with every property a script touches, and of what type an
        // Instance is never changes: looked for once per type, on each thread.
        thread_local std::unordered_map<const std::type_info *, const ClassInfo *> known;
        const std::type_info *type = &typeid(instance);
        if (const auto found = known.find(type); found != known.end())
            return found->second;
        const ClassInfo *match = nullptr;
        for (const ClassInfo &info : classes_)
            if (info.matches(instance)) {
                match = &info;
                break;
            }
        known.emplace(type, match);
        return match;
    }

    const ClassInfo *Registry::find(const std::string_view className) const {
        if (!classByName_.empty()) {
            const auto found = classByName_.find(className);
            return found == classByName_.end() ? nullptr : &classes_[found->second];
        }
        // While the table is still being built.
        for (const ClassInfo &info : classes_)
            if (info.name == className)
                return &info;
        return nullptr;
    }

    std::string_view Registry::className(const Instance &instance) const {
        const ClassInfo *info = classOf(instance);
        return info != nullptr ? info->name : "Instance";
    }

    std::vector<const PropertyInfo *> Registry::propertiesOf(const Instance &instance) const {
        const ClassInfo *info = classOf(instance);
        if (info == nullptr) return {};
        return chainProperties_[static_cast<std::size_t>(info - classes_.data())];
    }

    const PropertyInfo *Registry::property(const Instance &instance, const std::string_view name) const {
        const ClassInfo *info = classOf(instance);
        if (info == nullptr) return nullptr;
        const auto &lookup = propertyByName_[static_cast<std::size_t>(info - classes_.data())];
        const auto found = lookup.find(name);
        return found == lookup.end() ? nullptr : found->second;
    }

    std::unique_ptr<Instance> Registry::create(const std::string_view className) const {
        const ClassInfo *info = find(className);
        if (info == nullptr || !info->create)
            throw std::invalid_argument("cannot create an Instance of class '" + std::string{className} + "'");
        return info->create();
    }

    std::vector<const ClassInfo *> Registry::creatableClasses() const {
        std::vector<const ClassInfo *> creatable;
        for (const ClassInfo &info : classes_)
            if (info.create && !info.insertCategory.empty())
                creatable.push_back(&info);
        return creatable;
    }

    std::string toDisplayString(const PropertyInfo &info, const PropertyValue &value) {
        return std::visit([&](const auto &held) -> std::string {
            using T = std::decay_t<decltype(held)>;
            if constexpr (std::is_same_v<T, bool>) {
                return held ? "true" : "false";
            } else if constexpr (std::is_same_v<T, double>) {
                if (std::isinf(held))
                    return held > 0 ? "∞" : "-∞";
                return formatNumber(held);
            } else if constexpr (std::is_same_v<T, std::string>) {
                return held;
            } else if constexpr (std::is_same_v<T, glm::vec3>) {
                if (info.type == PropertyType::Color)
                    return formatNumber(std::round(held.x * 255.0)) + ", " +
                           formatNumber(std::round(held.y * 255.0)) + ", " +
                           formatNumber(std::round(held.z * 255.0));
                return formatNumber(held.x) + ", " + formatNumber(held.y) + ", " + formatNumber(held.z);
            } else if constexpr (std::is_same_v<T, glm::quat>) {
                const glm::vec3 euler = glm::degrees(glm::eulerAngles(held));
                return formatNumber(euler.x) + ", " + formatNumber(euler.y) + ", " + formatNumber(euler.z);
            } else if constexpr (std::is_same_v<T, glm::vec2>) {
                return formatNumber(held.x) + ", " + formatNumber(held.y);
            } else if constexpr (std::is_same_v<T, glm::vec4>) {
                return formatNumber(held.x) + ", " + formatNumber(held.y) + ", " + formatNumber(held.z) + ", " +
                       formatNumber(held.w);
            } else {
                return held != nullptr ? held->name() : std::string{"nil"};
            }
        }, value);
    }
}
