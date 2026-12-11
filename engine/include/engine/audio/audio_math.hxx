#ifndef YORK_ENGINE_AUDIO_MATH_HXX
#define YORK_ENGINE_AUDIO_MATH_HXX

#include <glm/glm.hpp>

namespace york::engine::audio {
    // Playback speed is kept inside this range however the time scale and a
    // Sound's own Pitch combine, so the resampler never sees 0 or an extreme.
    inline constexpr float kMinPitch = 1.0f / 16.0f;
    inline constexpr float kMaxPitch = 8.0f;

    // Linear gain for a source `distance` meters from the listener: 1 inside
    // `rollOffMin`, 0 at and beyond `rollOffMax`, and in between inverse
    // distance tapered to zero (min / d * (max - d) / (max - min)).
    [[nodiscard]] float distanceGain(float distance, float rollOffMin, float rollOffMax);

    // Stereo pan in [-1, 1] (-1 hard left): how far to the listener's right
    // the source sits, over its distance. A source within a meter of the
    // listener pans proportionally less instead of snapping across.
    [[nodiscard]] float panFor(const glm::vec3 &listenerPosition, const glm::vec3 &listenerRight,
                               const glm::vec3 &sourcePosition);

    // The backend's pan is linear (a hard pan doubles the louder channel);
    // multiplying the volume by this keeps total power equal at every pan.
    [[nodiscard]] float panCompensation(float pan);

    // Playback speed of a voice: its own pitch, times the game's time scale
    // when it follows it, clamped to [kMinPitch, kMaxPitch].
    [[nodiscard]] float effectivePitch(float pitch, float timeScale, bool followTimeScale);
}

#endif // YORK_ENGINE_AUDIO_MATH_HXX
