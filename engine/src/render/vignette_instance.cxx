#include "engine/render/vignette_instance.hxx"

#include <cmath>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace york::engine {
    namespace {
        float checked(const float value, const float low, const float high, const std::string_view name) {
            if (!std::isfinite(value) || value < low || value > high)
                throw std::invalid_argument(std::string{name} + " must be between " +
                                            std::to_string(low) + " and " + std::to_string(high));
            return value;
        }
    }

    VignetteInstance::VignetteInstance(std::string name)
        : Instance{{}, InstanceType::Nothing, std::move(name)} {
        vignette_.intensity = 0.5f;
    }

    void VignetteInstance::setIntensity(const float intensity) {
        vignette_.intensity = checked(intensity, 0.0f, 1.0f, "Intensity");
        VignetteChanged.fire();
    }

    void VignetteInstance::setColor(const glm::vec3 color) {
        if (!std::isfinite(color.r) || !std::isfinite(color.g) || !std::isfinite(color.b))
            throw std::invalid_argument("Color must be finite");
        vignette_.color = glm::clamp(color, 0.0f, 1.0f);
        VignetteChanged.fire();
    }

    void VignetteInstance::setRadius(const float radius) {
        vignette_.radius = checked(radius, 0.0f, 1.5f, "Radius");
        VignetteChanged.fire();
    }

    void VignetteInstance::setSoftness(const float softness) {
        vignette_.softness = checked(softness, 0.0f, 2.0f, "Softness");
        VignetteChanged.fire();
    }

    void VignetteInstance::setBlur(const float blur) {
        vignette_.blur = checked(blur, 0.0f, 1.0f, "Blur");
        VignetteChanged.fire();
    }

    void VignetteInstance::setEnabled(const bool enabled) {
        enabled_ = enabled;
        VignetteChanged.fire();
    }
}
