#ifndef YORK_ENGINE_BASE_PART_HXX
#define YORK_ENGINE_BASE_PART_HXX

#include <optional>
#include <string>

#include <glm/glm.hpp>

#include "engine/physics/instances/physical_instance.hxx"
#include "engine/render/renderable_instance.hxx"

namespace york::engine {
    // An axis-aligned box in a part's own space (Size already applied).
    struct LocalBounds {
        glm::vec3 min{-0.5f};
        glm::vec3 max{0.5f};
    };

    // Shared behavior for geometry-bearing parts: a local/world PFrame, size,
    // visibility, material override, and the renderable Instance capability.
    class BasePart : public PhysicalInstance, public RenderableInstance {
    public:
        [[nodiscard]] render::RenderItem visualTransform() const override;
        [[nodiscard]] Instance &instance() noexcept override { return *this; }

        [[nodiscard]] const glm::vec3 &size() const noexcept { return size_; }
        [[nodiscard]] const std::optional<render::MaterialId> &materialOverride() const noexcept
            { return materialOverride_; }
        // The built-in or photographic material this part asked for by name
        // ("" = the plain default). Saved in scenes; the VisualScene resolves it
        // to a MaterialId once a renderer exists, so a scene can be authored
        // and loaded without one.
        [[nodiscard]] const std::string &materialName() const noexcept { return materialName_; }
        [[nodiscard]] bool visible() const noexcept { return visible_; }
        [[nodiscard]] float roughnessOverride() const noexcept { return roughnessOverride_; }
        // What the part's geometry occupies, for bounding boxes: the Size box
        // unless the shape or mesh says otherwise.
        [[nodiscard]] virtual LocalBounds localBounds() const;
        // Multiplies the material's base color; white leaves it unchanged.
        [[nodiscard]] const glm::vec3 &color() const noexcept { return color_; }

        void setSize(glm::vec3 size);
        void setMaterialOverride(std::optional<render::MaterialId> material);
        // Names a material; clears any resolved id so it is looked up again.
        void setMaterialName(std::string name);
        // Records the id a name resolved to. Silent: it changes nothing the
        // renderer was not already about to show.
        void bindMaterialId(std::optional<render::MaterialId> material) noexcept { materialOverride_ = material; }
        void setVisible(bool visible);
        void setRoughnessOverride(float value);
        void setColor(glm::vec3 color);

        Event<glm::vec3, glm::vec3> SizeChanged;

    protected:
        BasePart(InstanceType instanceType, std::string name);
        [[nodiscard]] virtual render::MeshId meshId() const noexcept = 0;
        [[nodiscard]] std::vector<physics::Collider> defaultColliders() const override;

    private:
        glm::vec3 size_{1.0f};
        std::optional<render::MaterialId> materialOverride_;
        std::string materialName_;
        bool visible_{true};
        float roughnessOverride_{-1.0f};
        glm::vec3 color_{1.0f};
    };
}

#endif // YORK_ENGINE_BASE_PART_HXX
