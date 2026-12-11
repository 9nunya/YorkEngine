#ifndef YORK_ENGINE_MOTION_MATCHER_HXX
#define YORK_ENGINE_MOTION_MATCHER_HXX

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include "engine/animation/animation_clip.hxx"
#include "engine/animation/motion_database.hxx"

namespace york::engine {
    // Motion matching (Clavet 2016; Holden's "Code vs Data Driven
    // Displacement" layout). Plays the database forward from a cursor and,
    // every searchInterval seconds or at the end of a range, looks for the
    // frame whose features best match the current pose plus the desired
    // trajectory. A jump is hidden by inertialization: the pose offset at the
    // switch decays to zero with a critically damped spring, so there is no
    // cross-fade and no foot double-up.
    class MotionMatcher {
    public:
        struct Settings {
            float searchInterval{0.1f};
            // Half-life of the transition offset, seconds.
            float blendHalfLife{0.1f};
            // Frames on either side of the playing frame (same range) a
            // search may not jump to: those are just "keep playing".
            uint32_t ignoreNearby{20};
            // Frames before a range end that a search never lands on, and
            // that force a search once the cursor reaches them.
            uint32_t endMargin{10};
            // A jump must beat continuing by this much (normalized cost).
            float switchMargin{0.01f};
            // Only ranges whose name is `tag/...` are searched. Empty means
            // every range. Lets a character keep locomotion, crouch, combat
            // and one-shot action sets in one database without the fall or
            // writhe ranges competing with idle.
            std::string rangeTag;
        };

        explicit MotionMatcher(std::shared_ptr<const MotionDatabase> database);

        [[nodiscard]] const MotionDatabase &database() const noexcept { return *database_; }
        [[nodiscard]] Settings &settings() noexcept { return settings_; }

        // Desired future trajectory in model space, one entry per database
        // trajectory point: positions (x, z used) and facing directions
        // (x, z used; normalized here). Extra entries are ignored; missing
        // ones keep their previous value.
        void setTrajectory(std::span<const glm::vec3> positions, std::span<const glm::vec3> directions);
        // Next update searches regardless of the interval.
        void requestSearch() noexcept { forceSearch_ = true; }
        // Jumps straight to a frame with no blend (spawn, teleport).
        void reset(uint32_t frame = 0);

        // Restricts searches to `tag/...` ranges. Empty searches everything.
        void setRangeTag(std::string tag);
        [[nodiscard]] const std::string &rangeTag() const noexcept { return settings_.rangeTag; }

        // Locks playback to one named range, with no searching, starting
        // `startFrame` frames into it (clamped to the range; a get-up begins
        // from its lying frame, not the take's first). The matcher holds the
        // last frame and reports rangeFinished() until clearRangeLock() or
        // reset() is called.
        // Locks playback to one range from `startFrame`. By default the pose
        // cuts straight to it (a knockdown, where physics owns the mesh); with
        // `blend` the switch is inertialized from the current pose like a
        // search transition, so a visible pose eases over instead of snapping.
        void playRange(std::string_view name, uint32_t startFrame = 0, bool blend = false);
        void clearRangeLock() noexcept;
        [[nodiscard]] bool rangeFinished() const noexcept { return rangeFinished_; }
        [[nodiscard]] const std::string *findRange(std::string_view prefix) const;

        void update(float deltaSeconds);

        // Output pose, one entry per database joint (scale is 1).
        [[nodiscard]] const std::vector<JointTransform> &pose() const noexcept { return pose_; }
        [[nodiscard]] uint32_t frame() const noexcept { return static_cast<uint32_t>(cursor_); }
        [[nodiscard]] const std::string &rangeName() const;
        // The playing frame's root motion, model space.
        [[nodiscard]] glm::vec3 rootVelocity() const;
        [[nodiscard]] float rootYawRate() const;
        [[nodiscard]] uint8_t contacts() const;
        // Searches run and jumps taken since construction (diagnostics).
        [[nodiscard]] uint64_t searches() const noexcept { return searches_; }
        [[nodiscard]] uint64_t transitions() const noexcept { return transitions_; }
        // Cost of the last search's winner (normalized squared distance).
        [[nodiscard]] float lastCost() const noexcept { return lastCost_; }

        // Best frame for a normalized query (exposed for tests).
        [[nodiscard]] uint32_t search(std::span<const float> query, uint32_t current, float &cost) const;

    private:
        [[nodiscard]] bool rangeAllowed(const MotionDatabase::Range &range) const;
        void buildQuery(uint32_t current);
        // Pose at a fractional frame, interpolated within its range.
        void sample(double cursor, glm::vec3 &hips, std::vector<glm::quat> &rotations) const;
        // Database velocity at a whole frame (rotation-vector rate, m/s).
        void sampleVelocity(uint32_t frame, glm::vec3 &hips, std::vector<glm::vec3> &angular) const;
        void writePose();

        std::shared_ptr<const MotionDatabase> database_;
        Settings settings_;
        std::vector<float> query_;
        std::vector<glm::vec2> trajectoryPosition_;
        std::vector<glm::vec2> trajectoryDirection_;
        double cursor_{};
        float sinceSearch_{};
        bool forceSearch_{true};
        bool started_{false};
        // Last update step, for estimating pose velocity when a blended
        // playRange inertializes outside update().
        float lastDelta_{1.0f / 60.0f};

        // Inertialization offsets (rotation vectors for joints, metres for
        // the hips) and their velocities.
        std::vector<glm::vec3> offsetRotation_;
        std::vector<glm::vec3> offsetAngular_;
        glm::vec3 offsetHips_{0.0f};
        glm::vec3 offsetHipsVelocity_{0.0f};

        bool hasTrajectory_{false};
        const MotionDatabase::Range *lockedRange_{};
        bool rangeFinished_{false};
        // Database pose at the cursor (before offsets) and scratch.
        glm::vec3 destinationHips_{0.0f};
        std::vector<glm::quat> destination_;
        std::vector<glm::vec3> scratchAngular_;
        std::vector<JointTransform> pose_;
        std::vector<JointTransform> previousPose_;

        uint64_t searches_{};
        uint64_t transitions_{};
        float lastCost_{};
    };
}

#endif // YORK_ENGINE_MOTION_MATCHER_HXX
