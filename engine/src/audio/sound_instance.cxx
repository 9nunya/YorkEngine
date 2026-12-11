#include "engine/audio/sound_instance.hxx"

#include <cmath>
#include <stdexcept>
#include <utility>

#include "engine/audio/audio_service.hxx"
#include "engine/core/positional_instance.hxx"

namespace york::engine {
    namespace {
        void requireInRange(const float value, const float minimum, const float maximum, const char *name) {
            if (!std::isfinite(value) || value < minimum || value > maximum)
                throw std::invalid_argument(std::string{name} + " must be between " +
                                            std::to_string(minimum) + " and " + std::to_string(maximum));
        }
    }

    SoundInstance::SoundInstance(std::string name)
        : Instance{{}, InstanceType::Sound, std::move(name)} {}

    SoundInstance::~SoundInstance() {
        if (service_ != nullptr)
            service_->untrack(*this);
    }

    void SoundInstance::setSoundAsset(std::string assetId) {
        if (assetId == soundAsset_)
            return;
        stop();
        soundAsset_ = std::move(assetId);
    }

    void SoundInstance::setVolume(const float volume) {
        requireInRange(volume, 0.0f, 10.0f, "Volume");
        volume_ = volume;
    }

    void SoundInstance::setPitch(const float pitch) {
        requireInRange(pitch, 0.1f, 8.0f, "Pitch");
        pitch_ = pitch;
    }

    void SoundInstance::setAutoplay(const bool autoplay) noexcept {
        autoplay_ = autoplay;
        autoplayPending_ = autoplay && service_ != nullptr && state_ == State::Stopped;
    }

    void SoundInstance::setRollOffMinDistance(const float distance) {
        requireInRange(distance, 0.0f, 1.0e5f, "RollOffMinDistance");
        rollOffMin_ = distance;
    }

    void SoundInstance::setRollOffMaxDistance(const float distance) {
        requireInRange(distance, 0.0f, 1.0e5f, "RollOffMaxDistance");
        rollOffMax_ = distance;
    }

    float SoundInstance::timePosition() const {
        return voice_ != nullptr && service_ != nullptr ? service_->positionOf(*this) : seconds_;
    }

    void SoundInstance::setTimePosition(const float seconds) {
        requireInRange(seconds, 0.0f, 1.0e7f, "TimePosition");
        seconds_ = seconds;
        if (voice_ != nullptr && service_ != nullptr)
            service_->seek(*this, seconds);
    }

    float SoundInstance::timeLength() const {
        return service_ != nullptr ? service_->lengthOf(*this) : 0.0f;
    }

    void SoundInstance::play() {
        if (service_ != nullptr && state_ != State::Playing)
            service_->start(*this);
    }

    void SoundInstance::pause() {
        if (state_ == State::Playing && service_ != nullptr)
            service_->pause(*this);
    }

    void SoundInstance::stop() {
        if (service_ != nullptr)
            service_->stop(*this);
        state_ = State::Stopped;
        seconds_ = 0.0f;
    }

    const PositionalInstance *SoundInstance::spatialParent() const {
        for (const Instance *ancestor = parent(); ancestor != nullptr; ancestor = ancestor->parent())
            if (const auto *positional = dynamic_cast<const PositionalInstance *>(ancestor))
                return positional;
        return nullptr;
    }
}
