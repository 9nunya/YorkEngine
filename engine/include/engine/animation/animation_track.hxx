#ifndef YORK_ENGINE_ANIMATION_TRACK_HXX
#define YORK_ENGINE_ANIMATION_TRACK_HXX

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "engine/animation/animation_clip.hxx"
#include "engine/core/event.hxx"

namespace york::engine {
    // Higher priorities take their weight first; whatever they leave falls
    // through to lower ones and finally to the rig's own pose.
    enum class AnimationPriority : uint8_t {
        Core,
        Idle,
        Movement,
        Action,
        Action2,
        Action3,
        Action4,
    };

    inline constexpr std::array<std::string_view, 7> kAnimationPriorityNames{
        "Core", "Idle", "Movement", "Action", "Action2", "Action3", "Action4",
    };

    // One playback of a clip on an Animator: time, speed, weight and fades.
    // Created by AnimatorInstance::loadAnimation; scripts hold it as a handle.
    class AnimationTrack {
    public:
        static constexpr float kDefaultFadeTime = 0.1f;

        AnimationTrack(std::shared_ptr<const AnimationClip> clip, std::string name);

        [[nodiscard]] const std::string &name() const noexcept { return name_; }
        [[nodiscard]] const std::shared_ptr<const AnimationClip> &clip() const noexcept { return clip_; }
        [[nodiscard]] float length() const noexcept { return clip_->length(); }

        // True from play() until stop() or the end of a non-looped clip. A
        // stopped track still contributes while it fades out.
        [[nodiscard]] bool isPlaying() const noexcept { return playing_; }
        [[nodiscard]] float timePosition() const noexcept { return time_; }
        [[nodiscard]] float speed() const noexcept { return speed_; }
        [[nodiscard]] float weightTarget() const noexcept { return weightTarget_; }
        // The weight blending uses now, including fade progress.
        [[nodiscard]] float weightCurrent() const noexcept { return weightCurrent_; }
        [[nodiscard]] bool looped() const noexcept { return looped_; }
        [[nodiscard]] AnimationPriority priority() const noexcept { return priority_; }
        // Contributes to the pose this frame.
        [[nodiscard]] bool contributing() const noexcept { return weightCurrent_ > 0.0f; }
        // Neither playing nor fading: the Animator may forget it.
        [[nodiscard]] bool idle() const noexcept { return !playing_ && weightCurrent_ <= 0.0f; }

        // Starts from the beginning when not playing; when already playing
        // only weight and speed change. Fades from the current weight to
        // `weight` over `fadeTime` seconds (0 snaps).
        void play(float fadeTime = kDefaultFadeTime, float weight = 1.0f, float speed = 1.0f);
        void stop(float fadeTime = kDefaultFadeTime);
        void adjustWeight(float weight, float fadeTime = kDefaultFadeTime);
        // Negative plays backwards; 0 holds the current frame.
        void adjustSpeed(float speed);
        void setTimePosition(float time);
        void setLooped(bool looped);
        void setPriority(AnimationPriority priority);

        // Per-joint mask (layered animation: a wave on the upper body over
        // locomotion). The track's weight for a target is weightCurrent()
        // times its mask value; targets without an entry use the default
        // (1 unless set). What a masked track leaves falls through to lower
        // priorities and the base pose. Values are clamped to [0, 1].
        void setJointWeight(std::string_view target, float weight);
        void setDefaultJointWeight(float weight);
        void clearJointWeights() noexcept;
        [[nodiscard]] float jointWeight(std::string_view target) const;

        // Advances time and fades. Event notifications are queued and fired
        // by firePendingEvents so they run after the whole frame is posed.
        void advance(float deltaSeconds);
        void firePendingEvents();
        void discardPendingEvents() noexcept { pendingStopped_ = pendingLooped_ = pendingEnded_ = 0; }
        [[nodiscard]] bool hasPendingEvents() const noexcept {
            return pendingStopped_ != 0 || pendingLooped_ != 0 || pendingEnded_ != 0;
        }

        // Stopped: stop() or a non-looped clip reaching its end.
        // DidLoop: a looped clip wrapped. Ended: fully faded out after a stop.
        Event<> Stopped;
        Event<> DidLoop;
        Event<> Ended;

    private:
        void setWeightTarget(float weight, float fadeTime);

        std::shared_ptr<const AnimationClip> clip_;
        std::string name_;
        float time_{};
        float speed_{1.0f};
        float weightTarget_{};
        float weightCurrent_{};
        // Weight units per second; infinite snaps.
        float fadeRate_{};
        bool playing_{};
        bool looped_{};
        bool endedReported_{true};
        AnimationPriority priority_{AnimationPriority::Core};
        std::vector<std::pair<std::string, float>> jointWeights_;
        float defaultJointWeight_{1.0f};
        uint32_t pendingStopped_{};
        uint32_t pendingLooped_{};
        uint32_t pendingEnded_{};
    };
}

#endif // YORK_ENGINE_ANIMATION_TRACK_HXX
