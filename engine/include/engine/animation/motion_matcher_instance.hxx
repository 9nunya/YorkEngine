#ifndef YORK_ENGINE_MOTION_MATCHER_INSTANCE_HXX
#define YORK_ENGINE_MOTION_MATCHER_INSTANCE_HXX

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <glm/glm.hpp>

#include "engine/animation/motion_matcher.hxx"
#include "engine/core/instance.hxx"

namespace york::engine {
    class MeshPartInstance;

    // Motion matching on the skinned MeshPart it is parented to. The
    // AnimationSystem updates every MotionMatcher before any Animator, so
    // Animator tracks (emotes, a jump) layer over the matched base pose.
    //
    // Database joints are matched by name. The first database joint is the
    // hips: it gets translation and rotation; every other matched joint gets
    // rotation only. The MeshPart's own PFrame is the character's root, so
    // scripts move the MeshPart and read RootVelocity for the clip's intent.
    class MotionMatcherInstance final : public Instance {
    public:
        explicit MotionMatcherInstance(std::string name = "MotionMatcher");
        ~MotionMatcherInstance() override;

        // Replaces the database (and the matcher state). nullptr detaches.
        void setDatabase(std::shared_ptr<const MotionDatabase> database, std::string assetId);
        [[nodiscard]] const std::string &databaseAsset() const noexcept { return databaseAsset_; }
        [[nodiscard]] MotionMatcher *matcher() noexcept { return matcher_.get(); }
        [[nodiscard]] const MotionMatcher *matcher() const noexcept { return matcher_.get(); }

        [[nodiscard]] bool enabled() const noexcept { return enabled_; }
        void setEnabled(bool enabled) noexcept { enabled_ = enabled; }
        [[nodiscard]] float searchInterval() const noexcept { return settings_.searchInterval; }
        void setSearchInterval(float seconds);
        [[nodiscard]] float blendHalfLife() const noexcept { return settings_.blendHalfLife; }
        void setBlendHalfLife(float seconds);
        // Playback rate of the database (1 = as captured).
        [[nodiscard]] float playbackSpeed() const noexcept { return playbackSpeed_; }
        void setPlaybackSpeed(float speed);

        void setTrajectory(std::span<const glm::vec3> positions, std::span<const glm::vec3> directions);

        // Advances the matcher and poses the parent MeshPart.
        void update(float deltaSeconds);
        // Joints matched on the current parent (diagnostics).
        [[nodiscard]] std::size_t boundJointCount() const noexcept;

    private:
        void bind(MeshPartInstance &mesh);

        std::shared_ptr<const MotionDatabase> database_;
        std::string databaseAsset_;
        std::unique_ptr<MotionMatcher> matcher_;
        MotionMatcher::Settings settings_;
        bool enabled_{true};
        float playbackSpeed_{1.0f};

        // Mesh joint per database joint, for the mesh/skin it was built for.
        MeshPartInstance *boundMesh_{};
        const void *boundSkin_{};
        std::vector<std::optional<uint32_t>> joints_;
    };
}

#endif // YORK_ENGINE_MOTION_MATCHER_INSTANCE_HXX
