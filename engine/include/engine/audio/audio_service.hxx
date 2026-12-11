#ifndef YORK_ENGINE_AUDIO_SERVICE_HXX
#define YORK_ENGINE_AUDIO_SERVICE_HXX

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <glm/glm.hpp>

#include "engine/core/service.hxx"

namespace york::engine {
    class PositionalInstance;
    class SoundInstance;
    class World;

    enum class AudioBackend : std::uint8_t {
        // The default output device; with none available the service runs on
        // the silent backend instead and keeps working.
        Auto,
        // Never opens a device. Playback still advances in game time (sounds
        // end, Ended fires) and the mix can be pulled with render(). The
        // environment variable YORK_AUDIO=null forces this for any host.
        Null,
    };

    struct AudioConfig {
        AudioBackend backend{AudioBackend::Auto};
        // Mixing rate of the silent backend; a real device chooses its own.
        unsigned sampleRate{48000};
        std::size_t maxVoices{48};
        // Files longer than this are streamed instead of decoded up front.
        float streamAfterSeconds{8.0f};
    };

    // A fire-and-forget sound (impacts, footsteps). No position means 2D.
    struct OneShotOptions {
        std::optional<glm::vec3> position;
        float volume{1.0f};
        float pitch{1.0f};
        float rollOffMinDistance{4.0f};
        float rollOffMaxDistance{80.0f};
        // Named bus; empty for none.
        std::string_view group;
        bool affectedByTimeScale{true};
    };

    struct AudioListener {
        glm::vec3 position{0.0f};
        // Unit vector pointing to the listener's right.
        glm::vec3 right{1.0f, 0.0f, 0.0f};
    };

    namespace audio { struct Voice; }

    // Mixes every Sound in the World and every one-shot to the output.
    // Single-threaded: call it from the thread that owns the World. The mixing
    // itself runs on the device's own thread.
    class AudioService final : public Service {
    public:
        // Maps a stable asset ID to the audio file's bytes (loose project
        // file or game pack entry); nullopt for an unknown ID.
        using AssetProvider = std::function<std::optional<std::string>(std::string_view assetId)>;
        // The camera, or whatever else the host wants heard from; null for none.
        using ListenerProvider = std::function<const PositionalInstance *()>;
        using TimeScaleProvider = std::function<float()>;
        using DiagnosticHandler = std::function<void(std::string_view)>;

        explicit AudioService(World &world, AudioConfig config = {});
        ~AudioService() override;

        // True when sound is going to a real output device.
        [[nodiscard]] bool deviceAvailable() const noexcept;
        [[nodiscard]] unsigned sampleRate() const noexcept;

        void setAssetProvider(AssetProvider provider);
        void setListenerProvider(ListenerProvider provider);
        void setTimeScaleProvider(TimeScaleProvider provider);
        // Load failures and the like; stderr when unset. Reported once per asset.
        void setDiagnosticHandler(DiagnosticHandler handler);

        // 0..1 on top of every group.
        [[nodiscard]] float masterVolume() const noexcept;
        void setMasterVolume(float volume);
        // Groups exist once named; 1 until set. 0..10.
        [[nodiscard]] float groupVolume(std::string_view group) const;
        void setGroupVolume(std::string_view group, float volume);

        // Listens from this instance instead of the camera; null goes back to
        // the camera. Forgotten if the instance is destroyed.
        void setListener(const PositionalInstance *listener);
        [[nodiscard]] AudioListener listener() const;

        // Decodes an asset now instead of on first play. False if it failed.
        bool preload(std::string_view assetId);
        // Drops every decoded asset and remembered failure, so the next play
        // reads the files again (project switch, editor Stop). Sounds already
        // playing finish with the data they have.
        void forgetAssets();
        // Starts a one-shot; false if it was not started (unknown or broken
        // asset, out of earshot, or the voice limit and everything playing is
        // louder). Never throws and never blocks on I/O after the first play.
        bool playOneShot(std::string_view assetId, const OneShotOptions &options = {});
        void stopAll();

        [[nodiscard]] std::size_t maxVoices() const noexcept;
        // 1..128. Voices beyond a lower limit are cut, quietest first.
        void setMaxVoices(std::size_t count);
        [[nodiscard]] std::size_t activeVoices() const noexcept;

        // Once per frame: moves voices with their instances and the listener,
        // applies volume, pan and pitch, ends finished sounds (firing Ended)
        // and starts Autoplay sounds. On the silent backend it also advances
        // playback by `deltaSeconds`.
        void update(float deltaSeconds);
        // While suspended nothing plays and time does not advance (editor
        // Pause). Voices keep their position.
        void setSuspended(bool suspended);

        // Pulls `frames` stereo float frames of the mix into `output`
        // (frames * 2 floats). Only on the silent backend, where it is the
        // way to hear what would have played; returns 0 with a device.
        std::size_t render(float *output, std::size_t frames);

    private:
        friend class SoundInstance;
        void start(SoundInstance &sound);
        void pause(SoundInstance &sound);
        void stop(SoundInstance &sound);
        void seek(SoundInstance &sound, float seconds);
        void untrack(SoundInstance &sound);
        [[nodiscard]] float positionOf(const SoundInstance &sound) const;
        [[nodiscard]] float lengthOf(const SoundInstance &sound) const;

        class Impl;
        std::unique_ptr<Impl> impl_;
    };
}

#endif // YORK_ENGINE_AUDIO_SERVICE_HXX
