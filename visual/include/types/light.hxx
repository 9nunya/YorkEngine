#ifndef YORK_LIGHT_HXX
#define YORK_LIGHT_HXX

#include <cstdint>

#include <glm/glm.hpp>
#include <glm/trigonometric.hpp>

namespace york::types {
    enum class LightType : uint32_t {
        Directional = 0,
        Point = 1,
        Spot = 2,
    };

    // Inputs for the built-in forward lighting pass. Directional direction is
    // the vector from a surface toward the light. Spot direction points from
    // the light into the scene. The renderer currently supports one shadow
    // casting directional light per frame.
    struct Light {
        LightType type{LightType::Directional};
        glm::vec3 position{0.0f};
        glm::vec3 directionToLight{
            glm::normalize(glm::vec3{0.5f, 1.1f, 0.6f})};
        glm::vec3 spotDirection{0.0f, -1.0f, 0.0f};
        glm::vec3 color{1.0f, 0.98f, 0.94f};
        float intensity{1.2f};
        float range{20.0f};
        float innerConeCos{0.94f};
        float outerConeCos{0.86f};
        bool castsShadows{false};
        float shadowRadius{12.0f};
        float distance{30.0f};
    };

    inline constexpr uint32_t kMaxFrameLights = 16;

    // Temporary single directional light. directionToLight is the normalized
    // vector pointing from a shaded point toward the light; both color and
    // ambient are linear values (not sRGB-encoded).
    struct DirectionalLight {
        glm::vec3 directionToLight{
            glm::normalize(glm::vec3{0.5f, 1.1f, 0.6f})};
        glm::vec3 color{1.0f, 0.98f, 0.94f};
        float intensity{1.2f};
        glm::vec3 ambient{0.18f, 0.18f, 0.2f};
        // Half-extent of the orthographic shadow frustum, and the distance the
        // virtual light sits from the scene origin along directionToLight.
        float shadowRadius{12.0f};
        float distance{30.0f};
    };
}

#endif // YORK_LIGHT_HXX
