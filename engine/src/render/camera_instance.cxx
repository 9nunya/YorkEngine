#include "engine/render/camera_instance.hxx"

#include <stdexcept>
#include <utility>

#include <glm/ext/matrix_clip_space.hpp>
#include <glm/gtc/constants.hpp>

namespace york::engine {
    CameraInstance::CameraInstance(std::string name)
        : PositionalInstance{{}, InstanceType::Camera, std::move(name)},
          fieldOfViewRadians_{glm::radians(60.0f)} {}

    render::RenderCamera CameraInstance::renderCamera(const float aspectRatio) const {
        const float safeAspect = aspectRatio > 0.0f ? aspectRatio : 1.0f;
        return {
            .view = glm::inverse(worldPFrame().matrix()),
            .projection = projectionOverride_.value_or(
                glm::perspectiveRH_ZO(fieldOfViewRadians_, safeAspect, nearPlane_, farPlane_)),
        };
    }

    void CameraInstance::setPerspective(
        const float fieldOfViewRadians,
        const float nearPlane,
        const float farPlane) {
        if (!(fieldOfViewRadians > 0.0f && fieldOfViewRadians < glm::pi<float>()) ||
            !(nearPlane > 0.0f) || !(farPlane > nearPlane))
            throw std::invalid_argument("camera perspective parameters are invalid");
        fieldOfViewRadians_ = fieldOfViewRadians;
        nearPlane_ = nearPlane;
        farPlane_ = farPlane;
        projectionOverride_.reset();
        ProjectionChanged.fire();
    }

    void CameraInstance::setProjectionMatrix(const glm::mat4 projection) {
        projectionOverride_ = projection;
        ProjectionChanged.fire();
    }

    void CameraInstance::usePerspectiveProjection() {
        if (!projectionOverride_)
            return;
        projectionOverride_.reset();
        ProjectionChanged.fire();
    }
}
