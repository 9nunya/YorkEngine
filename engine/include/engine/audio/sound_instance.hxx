#ifndef YORK_ENGINE_SOUND_INSTANCE_HXX
#define YORK_ENGINE_SOUND_INSTANCE_HXX

#include <cstdint>
#include <string>
#include <utility>

#include "engine/core/instance.hxx"

namespace york::engine {
    class AudioService;
    class PositionalInstance;
    namespace audio { struct Voice; }

    // A sound placed in the World. Parented under a positional instance (a
    // Part, a Camera) it is 3D: heard from that instance's position, quieter
    // with distance, panned by where it sits against the listener. Anywhere
    // else it is 2D. It plays only while it is in the World with an
    // AudioService running; otherwise every call is a no-op.
    class SoundInstance final : public Instance {
    public:
        explicit SoundInstance(std::string name = "Sound");
        ~SoundInstance() override;

        // Stable project asset ID (.yorkasset sidecar) of the audio file; empty
        // for none. Changing it stops playback.
        [[nodiscard]] const std::string &soundAsset() const noexcept { return soundAsset_; }
        void setSoundAsset(std::string assetId);

        // Setters reject out-of-range or non-finite values with std::invalid_argument.
        [[nodiscard]] float volume() const noexcept { return volume_; }
        void setVolume(float volume);
        // Playback speed.
        [[nodiscard]] float pitch() const noexcept { return pitch_; }
        void setPitch(float pitch);
        [[nodiscard]] bool looped() const noexcept { return looped_; }
        void setLooped(bool looped) noexcept { looped_ = looped; }
        // Named bus whose volume scales this sound; empty for none.
        [[nodiscard]] const std::string &group() const noexcept { return group_; }
        void setGroup(std::string group) { group_ = std::move(group); }
        // Meters: full volume inside Min, silent from Max. Max at or below Min
        // is allowed and means a hard cut at Min.
        [[nodiscard]] float rollOffMinDistance() const noexcept { return rollOffMin_; }
        void setRollOffMinDistance(float distance);
        [[nodiscard]] float rollOffMaxDistance() const noexcept { return rollOffMax_; }
        void setRollOffMaxDistance(float distance);
        // Whether the playback pitch follows the game's time scale.
        [[nodiscard]] bool affectedByTimeScale() const noexcept { return affectedByTimeScale_; }
        void setAffectedByTimeScale(bool affected) noexcept { affectedByTimeScale_ = affected; }
        // Starts playing once on the next update of a running game after the
        // Sound is in the World with this set (not while a scene is only being
        // edited).
        [[nodiscard]] bool autoplay() const noexcept { return autoplay_; }
        void setAutoplay(bool autoplay) noexcept;

        [[nodiscard]] bool playing() const noexcept { return state_ == State::Playing; }
        [[nodiscard]] bool paused() const noexcept { return state_ == State::Paused; }
        // Seconds from the start. Valid in every state; a stopped sound is at 0.
        [[nodiscard]] float timePosition() const;
        void setTimePosition(float seconds);
        // Seconds; 0 when not known (never played, or a long streamed ogg).
        [[nodiscard]] float timeLength() const;

        // Stopped: starts at timePosition. Paused: resumes. Playing: no-op.
        void play();
        // Keeps the position and gives the voice back.
        void pause();
        // Back to the start.
        void stop();

        // A non-looping sound reached its end. Not fired by stop(), by leaving
        // the World, or when the voice limit cut the sound.
        Event<> Ended;

    private:
        friend class AudioService;
        enum class State : std::uint8_t { Stopped, Playing, Paused };

        // The nearest positional ancestor, or null for a 2D sound.
        [[nodiscard]] const PositionalInstance *spatialParent() const;

        std::string soundAsset_;
        std::string group_;
        float volume_{1.0f};
        float pitch_{1.0f};
        float rollOffMin_{4.0f};
        float rollOffMax_{80.0f};
        bool looped_{};
        bool affectedByTimeScale_{true};
        bool autoplay_{};
        State state_{State::Stopped};
        // Where a paused or not yet started sound resumes.
        float seconds_{};
        // Owned by the AudioService that tracks this sound (null when none).
        AudioService *service_{};
        audio::Voice *voice_{};
        bool autoplayPending_{};
    };
}

#endif // YORK_ENGINE_SOUND_INSTANCE_HXX
