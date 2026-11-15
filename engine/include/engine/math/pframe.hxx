#ifndef YORK_ENGINE_PFRAME_HXX
#define YORK_ENGINE_PFRAME_HXX

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtx/quaternion.hpp>

namespace york::engine {
    // A rigid positional frame: translation plus orientation, with no scale.
    // Positions and rotations are local to the nearest PositionalInstance parent.
    struct PFrame {
        glm::vec3 position{0.0f};
        glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};

        [[nodiscard]] glm::mat4 matrix() const {
            return glm::translate(glm::mat4{1.0f}, position) * glm::mat4_cast(rotation);
        }

        [[nodiscard]] glm::vec3 transformPoint(const glm::vec3 &point) const {
            return position + rotation * point;
        }

        [[nodiscard]] PFrame inverse() const {
            const glm::quat inverseRotation = glm::conjugate(glm::normalize(rotation));
            return {inverseRotation * -position, inverseRotation};
        }
    };

    [[nodiscard]] inline PFrame compose(const PFrame &parent, const PFrame &local) {
        return {
            .position = parent.position + parent.rotation * local.position,
            .rotation = glm::normalize(parent.rotation * local.rotation),
        };
    }
}

#endif // YORK_ENGINE_PFRAME_HXX
