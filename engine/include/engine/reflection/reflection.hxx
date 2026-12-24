#ifndef YORK_ENGINE_REFLECTION_HXX
#define YORK_ENGINE_REFLECTION_HXX

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <unordered_map>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include "render/resource_id.hxx"

namespace york::engine {
    class Instance;
    struct SkinnedMeshSource;
    struct LocalBounds;
    namespace physics { class Simulation; }
}

namespace york::engine::reflection {
    // What a property holds and how tools present it. The value variant is
    // deliberately small; the type says how to read it (a Color is a vec3 in
    // 0..1, an Enum is its option name, an Angle is degrees).
    enum class PropertyType : std::uint8_t {
        Bool,
        Number,
        Angle,
        String,
        Vector3,
        Color,
        Rotation,
        Enum,
        InstanceRef,
        // UI values: Vector2 and UDim are a vec2 (UDim is scale, offset),
        // Vector4 and UDim2 a vec4 (UDim2 is x scale, x offset, y scale, y offset).
        Vector2,
        Vector4,
        UDim,
        UDim2,
    };

    using PropertyValue = std::variant<bool, double, std::string, glm::vec3, glm::quat, Instance *, glm::vec2, glm::vec4>;

    // Engine services a property may need beyond the Instance itself.
    struct PropertyContext {
        // World gravity and body velocities live in the simulation.
        physics::Simulation *simulation{};
        // Turns a stable asset ID into an uploaded mesh. Empty when the host
        // cannot load assets; MeshPart then keeps the ID with no mesh.
        std::function<std::optional<render::MeshId>(std::string_view assetId)> resolveMesh;
        // The CPU skin of a skinned mesh asset (same key as resolveMesh);
        // null for a static mesh or when the host cannot load assets.
        std::function<std::shared_ptr<const SkinnedMeshSource>(std::string_view assetId)> resolveSkin;
        // The mesh's extents in its own units, for bounding boxes.
        std::function<std::optional<LocalBounds>(std::string_view assetId)> resolveMeshBounds;
    };

    struct PropertyInfo {
        std::string_view name;
        // Inspector grouping (Data, Transform, Physics, Appearance, ...).
        std::string_view category;
        PropertyType type{};
        // Always explicit for physical quantities (D10): m, kg, °, N·m, ...
        std::string_view unit;
        std::vector<std::string_view> enumOptions;
        // InstanceRef only: the class a referenced Instance has to be.
        std::string_view referenceClass;
        // Scenes store serialized properties; runtime state (velocity) is not.
        bool serialized{true};
        // When set and false for an Instance, scenes leave the property out
        // so the class default (or a StyleSheet) still applies on load.
        std::function<bool(const Instance &)> authored;
        double minimum{-1.0e30};
        double maximum{1.0e30};
        double dragSpeed{0.1};
        std::function<std::optional<PropertyValue>(const Instance &, const PropertyContext &)> get;
        // Empty for read-only properties. Throws std::invalid_argument for a
        // value the Instance rejects; the Instance is left unchanged then.
        std::function<void(Instance &, const PropertyValue &, const PropertyContext &)> set;

        [[nodiscard]] bool readOnly() const noexcept { return !set; }
    };

    struct ClassInfo {
        std::string_view name;
        std::string_view base;
        // Groups the Insert menu (Basic, Physics, Constraints, Rendering).
        std::string_view insertCategory;
        // Abstract classes have no factory.
        std::function<std::unique_ptr<Instance>()> create;
        std::function<bool(const Instance &)> matches;
        std::vector<PropertyInfo> properties;
    };

    // One table of every Instance class and its authored properties. Tools
    // (Inspector, scene codec, Insert menu) read it instead of hard-coding
    // classes, and every setter calls the Instance's own setter so the same
    // events fire as for a Luau or C++ edit.
    class Registry {
    public:
        [[nodiscard]] static const Registry &instance();

        // Most-derived class first.
        [[nodiscard]] const ClassInfo *classOf(const Instance &instance) const;
        [[nodiscard]] const ClassInfo *find(std::string_view className) const;
        [[nodiscard]] std::string_view className(const Instance &instance) const;
        // Base class properties first, in declaration order.
        [[nodiscard]] std::vector<const PropertyInfo *> propertiesOf(const Instance &instance) const;
        [[nodiscard]] const PropertyInfo *property(const Instance &instance, std::string_view name) const;
        [[nodiscard]] std::unique_ptr<Instance> create(std::string_view className) const;
        [[nodiscard]] std::vector<const ClassInfo *> creatableClasses() const;
        [[nodiscard]] std::span<const ClassInfo> classes() const noexcept { return classes_; }

    private:
        Registry();
        std::vector<ClassInfo> classes_;
        // Built once the table is final: class by name (the first of that name), and for each
        // class its base-first property list with a name -> first descriptor lookup.
        std::unordered_map<std::string_view, std::size_t> classByName_;
        std::vector<std::vector<const PropertyInfo *>> chainProperties_;
        std::vector<std::unordered_map<std::string_view, const PropertyInfo *>> propertyByName_;
    };

    // Readable form for logs, Output and tests: "1.5, 0, -2", "Dynamic", ...
    [[nodiscard]] std::string toDisplayString(const PropertyInfo &info, const PropertyValue &value);
}

#endif // YORK_ENGINE_REFLECTION_HXX
