#include "engine/render/base_part.hxx"

#include <cmath>
#include <stdexcept>
#include <utility>

#include <glm/gtc/matrix_transform.hpp>

namespace york::engine {
    BasePart::BasePart(const InstanceType instanceType, std::string name)
        : PhysicalInstance{instanceType, std::move(name)} {
        addClassAttribute(ClassAttribute::Renderable);
    }

    std::vector<physics::Collider> BasePart::defaultColliders() const {
        return {physics::Collider{.geometry = physics::Shapes::Box{size_.x, size_.z, size_.y}}};
    }

    render::RenderItem BasePart::visualTransform() const {
        return {
            .mesh = meshId(),
            .worldTransform = glm::scale(worldPFrame().matrix(), size_),
            .materialOverride = materialOverride_,
            .visible = visible_,
            .color = glm::vec4{color_, 1.0f},
            .roughnessOverride = roughnessOverride_,
        };
    }

    LocalBounds BasePart::localBounds() const {
        return {-0.5f * size_, 0.5f * size_};
    }

    void BasePart::setSize(const glm::vec3 size) {
        if (!std::isfinite(size.x) || !std::isfinite(size.y) || !std::isfinite(size.z) ||
            size.x <= 0.0f || size.y <= 0.0f || size.z <= 0.0f)
            throw std::invalid_argument("BasePart size components must be finite and positive");
        if (size_.x == size.x && size_.y == size.y && size_.z == size.z)
            return;

        const glm::vec3 oldSize = size_;
        size_ = size;
        SizeChanged.fire(size_, oldSize);
        defaultCollidersChanged();
        VisualChanged.fire();
    }

    void BasePart::setMaterialOverride(std::optional<render::MaterialId> material) {
        if (materialOverride_ == material)
            return;
        materialOverride_ = material;
        VisualChanged.fire();
    }

    void BasePart::setMaterialName(std::string name) {
        if (materialName_ == name)
            return;
        materialName_ = std::move(name);
        materialOverride_.reset();
        VisualChanged.fire();
    }

    void BasePart::setColor(const glm::vec3 color) {
        if (!std::isfinite(color.x) || !std::isfinite(color.y) || !std::isfinite(color.z) ||
            color.x < 0.0f || color.y < 0.0f || color.z < 0.0f)
            throw std::invalid_argument("BasePart color components must be finite and non-negative");
        if (color_ == color)
            return;
        color_ = color;
        VisualChanged.fire();
    }

    void BasePart::setRoughnessOverride(const float value) {
        if (!std::isfinite(value) || value < -1.0f || value > 1.0f)
            throw std::invalid_argument("RoughnessOverride must be -1 or between 0 and 1");
        if (value < 0.0f && value != -1.0f)
            throw std::invalid_argument("RoughnessOverride must be -1 or between 0 and 1");
        if (roughnessOverride_ == value) return;
        roughnessOverride_ = value;
        VisualChanged.fire();
    }

    void BasePart::setVisible(const bool visible) {
        if (visible_ == visible)
            return;
        visible_ = visible;
        VisualChanged.fire();
    }
}
