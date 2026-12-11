#include "engine/animation/animation_track.hxx"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace york::engine {
    namespace {
        void requireFinite(const float value, const char *what) {
            if (!std::isfinite(value))
                throw std::invalid_argument(std::string{what} + " must be finite");
        }

        void requireFade(const float fadeTime) {
            if (!std::isfinite(fadeTime) || fadeTime < 0.0f)
                throw std::invalid_argument("fade time must be finite and not negative");
        }
    }

    AnimationTrack::AnimationTrack(std::shared_ptr<const AnimationClip> clip, std::string name)
        : clip_{std::move(clip)}, name_{std::move(name)} {
        if (!clip_)
            throw std::invalid_argument("an AnimationTrack needs a clip");
    }

    void AnimationTrack::setWeightTarget(const float weight, const float fadeTime) {
        requireFade(fadeTime);
        if (!std::isfinite(weight) || weight < 0.0f)
            throw std::invalid_argument("weight must be finite and not negative");
        weightTarget_ = weight;
        const float distance = std::abs(weightTarget_ - weightCurrent_);
        fadeRate_ = fadeTime > 0.0f ? distance / fadeTime : std::numeric_limits<float>::infinity();
    }

    void AnimationTrack::play(const float fadeTime, const float weight, const float speed) {
        requireFinite(speed, "speed");
        setWeightTarget(weight, fadeTime);
        speed_ = speed;
        if (!playing_) {
            // Restarts a stopped (even still fading) track from its start:
            // the end for one that plays backwards.
            time_ = speed_ < 0.0f ? length() : 0.0f;
            playing_ = true;
        }
        endedReported_ = false;
        if (fadeRate_ == std::numeric_limits<float>::infinity())
            weightCurrent_ = weightTarget_;
    }

    void AnimationTrack::stop(const float fadeTime) {
        requireFade(fadeTime);
        setWeightTarget(0.0f, fadeTime);
        if (fadeRate_ == std::numeric_limits<float>::infinity())
            weightCurrent_ = 0.0f;
        if (playing_) {
            playing_ = false;
            ++pendingStopped_;
        }
    }

    void AnimationTrack::adjustWeight(const float weight, const float fadeTime) {
        setWeightTarget(weight, fadeTime);
        if (fadeRate_ == std::numeric_limits<float>::infinity())
            weightCurrent_ = weightTarget_;
    }

    void AnimationTrack::adjustSpeed(const float speed) {
        requireFinite(speed, "speed");
        speed_ = speed;
    }

    void AnimationTrack::setTimePosition(const float time) {
        requireFinite(time, "time position");
        const float length = this->length();
        if (length <= 0.0f) {
            time_ = 0.0f;
            return;
        }
        time_ = looped_ ? std::fmod(std::fmod(time, length) + length, length)
                        : std::clamp(time, 0.0f, length);
    }

    void AnimationTrack::setLooped(const bool looped) { looped_ = looped; }
    void AnimationTrack::setPriority(const AnimationPriority priority) { priority_ = priority; }

    void AnimationTrack::advance(const float deltaSeconds) {
        if (playing_) {
            const float length = this->length();
            if (length <= 0.0f) {
                // A single pose: it holds while looped, otherwise it is done.
                time_ = 0.0f;
                if (!looped_)
                    stop();
            } else {
                time_ += deltaSeconds * speed_;
                if (looped_) {
                    if (time_ >= length || time_ < 0.0f) {
                        const float wraps = std::floor(time_ / length);
                        time_ -= wraps * length;
                        // fmod rounding can leave exactly `length`.
                        if (time_ >= length) time_ = 0.0f;
                        pendingLooped_ += static_cast<uint32_t>(std::min(std::abs(wraps), 1.0e6f));
                    }
                } else if (time_ >= length || time_ < 0.0f) {
                    // Hold the last frame while the stop fades it out.
                    time_ = std::clamp(time_, 0.0f, length);
                    stop();
                }
            }
        }

        if (weightCurrent_ != weightTarget_) {
            const float step = fadeRate_ * deltaSeconds;
            if (!std::isfinite(step) || std::abs(weightTarget_ - weightCurrent_) <= step)
                weightCurrent_ = weightTarget_;
            else
                weightCurrent_ += weightTarget_ > weightCurrent_ ? step : -step;
        }

        if (!playing_ && weightCurrent_ <= 0.0f && !endedReported_) {
            endedReported_ = true;
            ++pendingEnded_;
        }
    }

    void AnimationTrack::firePendingEvents() {
        // Take the counts first: a listener may play or stop this track.
        const uint32_t stopped = std::exchange(pendingStopped_, 0);
        const uint32_t looped = std::exchange(pendingLooped_, 0);
        const uint32_t ended = std::exchange(pendingEnded_, 0);
        // One DidLoop per frame, however many wraps a huge step made.
        if (looped != 0)
            DidLoop.fire();
        for (uint32_t i = 0; i < stopped; ++i)
            Stopped.fire();
        for (uint32_t i = 0; i < ended; ++i)
            Ended.fire();
    }

    void AnimationTrack::setJointWeight(const std::string_view target, const float weight) {
        if (!std::isfinite(weight))
            throw std::invalid_argument("joint weight must be finite");
        const float clamped = std::clamp(weight, 0.0f, 1.0f);
        for (auto &[name, value] : jointWeights_)
            if (name == target) {
                value = clamped;
                return;
            }
        jointWeights_.emplace_back(std::string{target}, clamped);
    }

    void AnimationTrack::setDefaultJointWeight(const float weight) {
        if (!std::isfinite(weight))
            throw std::invalid_argument("joint weight must be finite");
        defaultJointWeight_ = std::clamp(weight, 0.0f, 1.0f);
    }

    void AnimationTrack::clearJointWeights() noexcept {
        jointWeights_.clear();
        defaultJointWeight_ = 1.0f;
    }

    float AnimationTrack::jointWeight(const std::string_view target) const {
        for (const auto &[name, value] : jointWeights_)
            if (name == target)
                return value;
        return defaultJointWeight_;
    }
}
