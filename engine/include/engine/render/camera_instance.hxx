#ifndef YORK_ENGINE_CAMERA_INSTANCE_HXX
#define YORK_ENGINE_CAMERA_INSTANCE_HXX

#include <optional>
#include <string>

#include <glm/glm.hpp>

#include "engine/core/positional_instance.hxx"
#include "render/render_frame.hxx"

namespace york::engine {
    class CameraInstance final : public PositionalInstance {
    public:
        explicit CameraInstance(std::string name = "Camera");

        [[nodiscard]] render::RenderCamera renderCamera(float aspectRatio) const;
        [[nodiscard]] float fieldOfViewRadians() const noexcept { return fieldOfViewRadians_; }
        [[nodiscard]] float nearPlane() const noexcept { return nearPlane_; }
        [[nodiscard]] float farPlane() const noexcept { return farPlane_; }

        void setPerspective(float fieldOfViewRadians, float nearPlane, float farPlane);
        void setProjectionMatrix(glm::mat4 projection);
        void usePerspectiveProjection();

        Event<> ProjectionChanged;

    private:
        float fieldOfViewRadians_;
        float nearPlane_{0.1f};
        float farPlane_{500.0f};
        std::optional<glm::mat4> projectionOverride_;
    };
}

#endif // YORK_ENGINE_CAMERA_INSTANCE_HXX
