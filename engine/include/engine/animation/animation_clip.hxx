#ifndef YORK_ENGINE_ANIMATION_CLIP_HXX
#define YORK_ENGINE_ANIMATION_CLIP_HXX

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include "types/animation_data.hxx"

namespace york::engine {
    // A local transform with scale. PFrame is rigid; bones may scale.
    struct JointTransform {
        glm::vec3 translation{0.0f};
        glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
        glm::vec3 scale{1.0f};

        [[nodiscard]] glm::mat4 matrix() const;
    };

    // Immutable, shareable keyframe data for one clip. Channels are grouped
    // by the name they animate; a target may animate any subset of its
    // translation, rotation, scale and field of view.
    class AnimationClip {
    public:
        struct Target {
            std::string name;
            std::optional<uint32_t> translation;
            std::optional<uint32_t> rotation;
            std::optional<uint32_t> scale;
            std::optional<uint32_t> fieldOfView;
            // The node's transform in the source file when it is not
            // animated. Joints of a different rig are driven by the offset
            // from this rest pose (see AnimatorInstance).
            JointTransform rest;
            glm::quat parentRotation{1.0f, 0.0f, 0.0f, 0.0f};
        };

        // Throws std::invalid_argument for malformed data (mismatched key and
        // value counts, unsorted or non-finite times).
        explicit AnimationClip(types::AnimationClipData data);

        [[nodiscard]] const std::string &name() const noexcept { return name_; }
        // Last keyframe time in seconds. Zero for a single-pose clip.
        [[nodiscard]] float length() const noexcept { return length_; }
        [[nodiscard]] const std::vector<Target> &targets() const noexcept { return targets_; }
        [[nodiscard]] const Target *findTarget(std::string_view name) const;

        // Value of channel `channel` at `time` (clamped to the keys). xyz for
        // translation/scale, a normalized xyzw quaternion for rotation, x for
        // field of view.
        [[nodiscard]] glm::vec4 sample(uint32_t channel, float time) const;
        // A target's transform at `time`; unanimated parts come from rest.
        [[nodiscard]] JointTransform sampleTransform(const Target &target, float time) const;

    private:
        std::string name_;
        float length_{};
        std::vector<types::AnimationChannelData> channels_;
        std::vector<Target> targets_;
    };

    [[nodiscard]] inline glm::quat quatFromXyzw(const glm::vec4 &value) {
        return glm::quat{value.w, value.x, value.y, value.z};
    }
}

#endif // YORK_ENGINE_ANIMATION_CLIP_HXX
