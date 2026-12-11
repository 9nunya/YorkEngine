#include "engine/audio/audio_math.hxx"

#include <algorithm>
#include <cmath>

namespace york::engine::audio {
    float distanceGain(const float distance, const float rollOffMin, const float rollOffMax) {
        if (distance <= rollOffMin)
            return 1.0f;
        if (distance >= rollOffMax)
            return 0.0f;
        return rollOffMin / distance * (rollOffMax - distance) / (rollOffMax - rollOffMin);
    }

    float panFor(const glm::vec3 &listenerPosition, const glm::vec3 &listenerRight,
                 const glm::vec3 &sourcePosition) {
        const glm::vec3 offset = sourcePosition - listenerPosition;
        const float distance = glm::length(offset);
        if (distance <= 1e-6f)
            return 0.0f;
        return std::clamp(glm::dot(offset, listenerRight) / std::max(distance, 1.0f), -1.0f, 1.0f);
    }

    float panCompensation(const float pan) {
        return 1.0f / std::sqrt(1.0f + pan * pan);
    }

    float effectivePitch(const float pitch, const float timeScale, const bool followTimeScale) {
        return std::clamp(followTimeScale ? pitch * timeScale : pitch, kMinPitch, kMaxPitch);
    }
}
