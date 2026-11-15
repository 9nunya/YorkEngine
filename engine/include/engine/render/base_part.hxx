#ifndef YORK_ENGINE_BASE_PART_HXX
#define YORK_ENGINE_BASE_PART_HXX

#include <optional>
#include <string>

#include <glm/glm.hpp>

#include "engine/physics/instances/physical_instance.hxx"
#include "engine/render/renderable_instance.hxx"

namespace york::engine {
    // Shared behavior for geometry-bearing parts: a local/world PFrame, size,
    // visibility, material override, and the renderable Instance capability.
    class BasePart : public PhysicalInstance, public RenderableInstance {
    public:
        [[nodiscard]] render::RenderItem visualTransform() const override;
        [[nodiscard]] Instance &instance() noexcept override { return *this; }

        [[nodiscard]] const glm::vec3 &size() const noexcept { return size_; }
        [[nodiscard]] const std::optional<render::MaterialId> &materialOverride() const noexcept
            { return materialOverride_; }
        [[nodiscard]] bool visible() const noexcept { return visible_; }
        // Multiplies the material's base color; white leaves it unchanged.
        [[nodiscard]] const glm::vec3 &color() const noexcept { return color_; }

        void setSize(glm::vec3 size);
        void setMaterialOverride(std::optional<render::MaterialId> material);
        void setVisible(bool visible);
        void setColor(glm::vec3 color);

        Event<glm::vec3, glm::vec3> SizeChanged;

    protected:
        BasePart(InstanceType instanceType, std::string name);
        [[nodiscard]] virtual render::MeshId meshId() const noexcept = 0;
        [[nodiscard]] std::vector<physics::Collider> defaultColliders() const override;

    private:
        glm::vec3 size_{1.0f};
        std::optional<render::MaterialId> materialOverride_;
        bool visible_{true};
        glm::vec3 color_{1.0f};
    };
}

#endif // YORK_ENGINE_BASE_PART_HXX
