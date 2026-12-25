#include "engine/audio/audio_service.hxx"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <vector>

#include "engine/audio/audio_decode.hxx"
#include "engine/audio/audio_math.hxx"
#include "engine/audio/sound_instance.hxx"
#include "engine/core/positional_instance.hxx"
#include "engine/core/world/world.hxx"
#include "miniaudio.h"

namespace york::engine {
    namespace audio {
        // One playing sound: a miniaudio node fed by either the shared decoded
        // clip or a private decoder over the clip's encoded bytes.
        struct Voice {
            ma_sound sound{};
            ma_audio_buffer_ref buffer{};
            ma_decoder decoder{};
            bool soundOpen{};
            bool decoderOpen{};
            std::shared_ptr<const AudioClip> clip;
            // The Sound this voice plays for; null for a one-shot.
            SoundInstance *owner{};
            std::uint64_t serial{};

            float volume{1.0f};
            float pitch{1.0f};
            bool looped{};
            bool followTimeScale{true};
            std::string group;
            bool spatial{};
            glm::vec3 position{0.0f};
            float rollOffMin{4.0f};
            float rollOffMax{80.0f};
            // Loudness at the last update; what stealing ranks voices by.
            float gain{};

            Voice() = default;
            Voice(const Voice &) = delete;
            Voice &operator=(const Voice &) = delete;

            ~Voice() {
                if (soundOpen)
                    ma_sound_uninit(&sound);
                if (decoderOpen)
                    ma_decoder_uninit(&decoder);
            }
        };
    }

    using audio::AudioClip;

    namespace {
        constexpr std::size_t kMaxVoiceLimit = 128;
        constexpr float kMaxVolume = 10.0f;

        void requireInRange(const float value, const float minimum, const float maximum, const char *name) {
            if (!std::isfinite(value) || value < minimum || value > maximum)
                throw std::invalid_argument(std::string{name} + " must be between " +
                                            std::to_string(minimum) + " and " + std::to_string(maximum));
        }

        [[nodiscard]] bool environmentRequestsNull() {
            const char *value = std::getenv("YORK_AUDIO");
            return value != nullptr && (std::strcmp(value, "null") == 0 || std::strcmp(value, "off") == 0);
        }
    }

    class AudioService::Impl {
    public:
        Impl(AudioService &owner, World &world, const AudioConfig &config)
            : owner{owner}, world{world}, config{config},
              maxVoices{std::clamp<std::size_t>(config.maxVoices, 1, kMaxVoiceLimit)} {
            ma_engine_config engineConfig = ma_engine_config_init();
            engineConfig.channels = 2;
            if (config.backend == AudioBackend::Auto && !environmentRequestsNull()) {
                engineReady = ma_engine_init(&engineConfig, &engine) == MA_SUCCESS;
                hasDevice = engineReady;
            }
            if (!engineReady) {
                // No device (CI, a headless box) or the silent backend was asked
                // for: mix in game time, never touch the machine's audio.
                engineConfig = ma_engine_config_init();
                engineConfig.noDevice = MA_TRUE;
                engineConfig.channels = 2;
                engineConfig.sampleRate = std::max(config.sampleRate, 8000u);
                engineReady = ma_engine_init(&engineConfig, &engine) == MA_SUCCESS;
                if (!engineReady)
                    report("cannot start the audio engine; sound is disabled");
            }

            reparenting = world.DescendantReparenting.connect([this](Instance *root, Instance *newParent) {
                if (root == nullptr || newParent == nullptr || !isInWorld(*newParent))
                    return;
                movingWithinWorld.insert(root);
                for (Instance *descendant : root->descendants())
                    movingWithinWorld.insert(descendant);
            });
            added = world.DescendantAdded.connect([this](Instance *, Instance *instance) {
                if (instance == nullptr)
                    return;
                if (movingWithinWorld.erase(instance) != 0)
                    return;
                if (auto *sound = dynamic_cast<SoundInstance *>(instance))
                    track(*sound);
            });
            removing = world.DescendantRemoving.connect([this](Instance *, Instance *instance) {
                if (instance == nullptr || movingWithinWorld.contains(instance))
                    return;
                if (auto *sound = dynamic_cast<SoundInstance *>(instance))
                    untrack(*sound);
            });
            for (Instance *instance : world.descendants())
                if (auto *sound = dynamic_cast<SoundInstance *>(instance))
                    track(*sound);
        }

        ~Impl() {
            reparenting.disconnect();
            added.disconnect();
            removing.disconnect();
            listenerDestroying.disconnect();
            for (SoundInstance *sound : sounds) {
                sound->service_ = nullptr;
                sound->voice_ = nullptr;
                sound->state_ = SoundInstance::State::Stopped;
            }
            // Voices (and their miniaudio nodes) go before the engine they belong to.
            voices.clear();
            if (engineReady)
                ma_engine_uninit(&engine);
        }

        // ---- reporting ------------------------------------------------------

        void report(const std::string_view message) const {
            if (diagnosticHandler)
                diagnosticHandler(message);
            else
                std::cerr << "audio: " << message << '\n';
        }

        // ---- assets ---------------------------------------------------------

        std::shared_ptr<const AudioClip> clipFor(const std::string_view assetId) {
            if (const auto found = clips.find(assetId); found != clips.end())
                return found->second;
            if (failedAssets.contains(assetId))
                return nullptr;
            std::string message;
            std::optional<std::string> bytes;
            try {
                if (assetProvider)
                    bytes = assetProvider(assetId);
            } catch (const std::exception &error) {
                // The file could not be read now (a drive that dropped out, say): the
                // next play tries again. Said once, until it has been read.
                if (unreadableAssets.emplace(assetId).second)
                    report("cannot read audio asset " + std::string{assetId} + ": " + error.what());
                return nullptr;
            }
            if (const auto unread = unreadableAssets.find(assetId); unread != unreadableAssets.end())
                unreadableAssets.erase(unread);
            try {
                if (!assetProvider) {
                    message = "no audio assets are available";
                } else if (bytes) {
                    auto clip = audio::decode(std::move(*bytes), config.streamAfterSeconds);
                    return clips.emplace(std::string{assetId}, std::move(clip)).first->second;
                } else {
                    message = "unknown asset";
                }
            } catch (const std::exception &error) {
                message = error.what();
            }
            failedAssets.emplace(assetId);
            report("cannot load audio asset " + std::string{assetId} + ": " + message);
            return nullptr;
        }

        // ---- listener -------------------------------------------------------

        [[nodiscard]] bool isInWorld(const Instance &instance) const noexcept {
            for (const Instance *node = &instance; node != nullptr; node = node->parent())
                if (node == &world)
                    return true;
            return false;
        }

        void setListener(const PositionalInstance *instance) {
            listenerDestroying.disconnect();
            listenerOverride = instance;
            if (instance != nullptr)
                listenerDestroying = const_cast<PositionalInstance *>(instance)->Destroying.connect(
                    [this](Instance *) { listenerOverride = nullptr; });
        }

        [[nodiscard]] AudioListener currentListener() const {
            const PositionalInstance *source = listenerOverride;
            if (source == nullptr && listenerProvider)
                source = listenerProvider();
            if (source == nullptr || source->isDestroyed())
                return {};
            const PFrame frame = source->worldPFrame();
            return {frame.position, frame.rotation * glm::vec3{1.0f, 0.0f, 0.0f}};
        }

        [[nodiscard]] float currentTimeScale() const {
            return timeScaleProvider ? timeScaleProvider() : 1.0f;
        }

        [[nodiscard]] float groupVolume(const std::string_view group) const {
            if (group.empty())
                return 1.0f;
            const auto found = groups.find(group);
            return found != groups.end() ? found->second : 1.0f;
        }

        // ---- voices ---------------------------------------------------------

        // Loudness a voice would have right now (everything but the master).
        [[nodiscard]] float audibility(const float volume, const std::string_view group, const bool spatial,
                                       const glm::vec3 &position, const float rollOffMin, const float rollOffMax,
                                       const AudioListener &listener) const {
            const float distance = spatial ? glm::length(position - listener.position) : 0.0f;
            return volume * groupVolume(group) *
                   (spatial ? audio::distanceGain(distance, rollOffMin, rollOffMax) : 1.0f);
        }

        void freeVoice(audio::Voice *voice) {
            const auto found = std::ranges::find_if(voices, [voice](const auto &entry) { return entry.get() == voice; });
            if (found == voices.end())
                return;
            if (voice->owner != nullptr) {
                voice->owner->voice_ = nullptr;
                voice->owner = nullptr;
            }
            voices.erase(found);
        }

        // Cuts a voice to make room. A Sound that loses its voice is stopped
        // without Ended.
        void steal(audio::Voice *voice) {
            if (SoundInstance *owner = voice->owner) {
                owner->state_ = SoundInstance::State::Stopped;
                owner->seconds_ = 0.0f;
            }
            freeVoice(voice);
        }

        // A slot for a new voice, cutting a quieter one when full; null when
        // the newcomer loses. Sounds outrank one-shots.
        audio::Voice *makeRoom(const bool forSound, const float newGain) {
            if (voices.size() < maxVoices)
                return nullptr;
            const auto quietest = [this](const bool wantSounds) {
                audio::Voice *victim = nullptr;
                for (const auto &entry : voices) {
                    if ((entry->owner != nullptr) != wantSounds)
                        continue;
                    if (victim == nullptr || entry->gain < victim->gain ||
                        (entry->gain == victim->gain && entry->serial < victim->serial))
                        victim = entry.get();
                }
                return victim;
            };
            if (audio::Voice *oneShot = quietest(false)) {
                if (forSound || oneShot->gain <= newGain)
                    return oneShot;
                return nullptr;
            }
            if (forSound)
                if (audio::Voice *sound = quietest(true); sound != nullptr && sound->gain < newGain)
                    return sound;
            return nullptr;
        }

        // Builds and starts a voice for `clip`. The caller has filled in the
        // parameters of `voice` and `startFrame` is in the clip's own frames.
        bool open(audio::Voice &voice, std::shared_ptr<const AudioClip> clip, const std::uint64_t startFrame) {
            if (!engineReady)
                return false;
            voice.clip = std::move(clip);
            const AudioClip &data = *voice.clip;
            ma_data_source *source = nullptr;
            if (data.streamed) {
                const ma_decoder_config decoderConfig = ma_decoder_config_init(ma_format_f32, 0, 0);
                if (ma_decoder_init_memory(data.encoded.data(), data.encoded.size(), &decoderConfig,
                                           &voice.decoder) != MA_SUCCESS)
                    return false;
                voice.decoderOpen = true;
                source = &voice.decoder;
            } else {
                if (ma_audio_buffer_ref_init(ma_format_f32, data.channels, data.pcm.data(), data.frames,
                                             &voice.buffer) != MA_SUCCESS)
                    return false;
                voice.buffer.sampleRate = data.sampleRate;
                source = &voice.buffer;
            }
            if (ma_sound_init_from_data_source(&engine, source, MA_SOUND_FLAG_NO_SPATIALIZATION, nullptr,
                                               &voice.sound) != MA_SUCCESS)
                return false;
            voice.soundOpen = true;
            // Positioning is done here (see audio_math.hxx), not by miniaudio.
            ma_sound_set_pan_mode(&voice.sound, ma_pan_mode_pan);
            if (startFrame != 0)
                ma_sound_seek_to_pcm_frame(&voice.sound, startFrame);
            return true;
        }

        // Pushes a voice's parameters to miniaudio.
        void apply(audio::Voice &voice, const AudioListener &listener, const float timeScale) {
            voice.gain = audibility(voice.volume, voice.group, voice.spatial, voice.position,
                                    voice.rollOffMin, voice.rollOffMax, listener);
            const float pan = voice.spatial ? audio::panFor(listener.position, listener.right, voice.position) : 0.0f;
            ma_sound_set_volume(&voice.sound, voice.gain * audio::panCompensation(pan));
            ma_sound_set_pan(&voice.sound, pan);
            ma_sound_set_pitch(&voice.sound, audio::effectivePitch(voice.pitch, timeScale, voice.followTimeScale));
            ma_sound_set_looping(&voice.sound, voice.looped ? MA_TRUE : MA_FALSE);
        }

        // Starts `voice`'s node; false means it could not and was discarded.
        audio::Voice *begin(std::unique_ptr<audio::Voice> voice, std::shared_ptr<const AudioClip> clip,
                            const std::uint64_t startFrame) {
            if (!open(*voice, std::move(clip), startFrame))
                return nullptr;
            apply(*voice, currentListener(), currentTimeScale());
            ma_sound_start(&voice->sound);
            voice->serial = ++serial;
            audio::Voice *raw = voice.get();
            voices.push_back(std::move(voice));
            return raw;
        }

        void start(SoundInstance &sound) {
            if (!engineReady || sound.service_ != &owner || sound.soundAsset().empty())
                return;
            auto clip = clipFor(sound.soundAsset());
            if (!clip)
                return;
            auto voice = std::make_unique<audio::Voice>();
            fillFromSound(*voice, sound);
            const AudioListener listener = currentListener();
            voice->gain = audibility(voice->volume, voice->group, voice->spatial, voice->position,
                                     voice->rollOffMin, voice->rollOffMax, listener);
            if (voices.size() >= maxVoices) {
                audio::Voice *victim = makeRoom(true, voice->gain);
                if (victim == nullptr)
                    return;
                steal(victim);
            }
            std::uint64_t startFrame = 0;
            if (sound.seconds_ > 0.0f) {
                startFrame = static_cast<std::uint64_t>(static_cast<double>(sound.seconds_) * clip->sampleRate);
                if (clip->frames != 0)
                    startFrame = std::min(startFrame, clip->frames - 1);
            }
            audio::Voice *started = begin(std::move(voice), std::move(clip), startFrame);
            if (started == nullptr)
                return;
            started->owner = &sound;
            sound.voice_ = started;
            sound.state_ = SoundInstance::State::Playing;
        }

        void fillFromSound(audio::Voice &voice, const SoundInstance &sound) const {
            voice.volume = sound.volume();
            voice.pitch = sound.pitch();
            voice.looped = sound.looped();
            voice.followTimeScale = sound.affectedByTimeScale();
            voice.group = sound.group();
            voice.rollOffMin = sound.rollOffMinDistance();
            voice.rollOffMax = sound.rollOffMaxDistance();
            const PositionalInstance *anchor = sound.spatialParent();
            voice.spatial = anchor != nullptr;
            if (anchor != nullptr)
                voice.position = anchor->worldPosition();
        }

        void pause(SoundInstance &sound) {
            if (sound.voice_ == nullptr)
                return;
            sound.seconds_ = positionOf(sound);
            freeVoice(sound.voice_);
            sound.state_ = SoundInstance::State::Paused;
        }

        void stop(SoundInstance &sound) {
            if (sound.voice_ != nullptr)
                freeVoice(sound.voice_);
        }

        void seek(SoundInstance &sound, const float seconds) {
            audio::Voice *voice = sound.voice_;
            if (voice == nullptr)
                return;
            auto frame = static_cast<std::uint64_t>(static_cast<double>(seconds) * voice->clip->sampleRate);
            if (voice->clip->frames != 0)
                frame = std::min(frame, voice->clip->frames - 1);
            ma_sound_seek_to_pcm_frame(&voice->sound, frame);
        }

        [[nodiscard]] float positionOf(const SoundInstance &sound) const {
            const audio::Voice *voice = sound.voice_;
            if (voice == nullptr || voice->clip->sampleRate == 0)
                return sound.seconds_;
            ma_uint64 cursor = 0;
            if (ma_sound_get_cursor_in_pcm_frames(&voice->sound, &cursor) != MA_SUCCESS)
                return sound.seconds_;
            return static_cast<float>(static_cast<double>(cursor) / voice->clip->sampleRate);
        }

        [[nodiscard]] float lengthOf(const SoundInstance &sound) const {
            if (sound.voice_ != nullptr)
                return static_cast<float>(sound.voice_->clip->durationSeconds());
            const auto found = clips.find(sound.soundAsset());
            return found != clips.end() ? static_cast<float>(found->second->durationSeconds()) : 0.0f;
        }

        void track(SoundInstance &sound) {
            if (sound.service_ == &owner)
                return;
            sound.service_ = &owner;
            sound.autoplayPending_ = sound.autoplay();
            sounds.push_back(&sound);
        }

        void untrack(SoundInstance &sound) {
            if (sound.service_ != &owner)
                return;
            stop(sound);
            sound.state_ = SoundInstance::State::Stopped;
            sound.seconds_ = 0.0f;
            sound.service_ = nullptr;
            std::erase(sounds, &sound);
        }

        bool playOneShot(const std::string_view assetId, const OneShotOptions &options) {
            requireInRange(options.volume, 0.0f, kMaxVolume, "Volume");
            requireInRange(options.pitch, 0.1f, 8.0f, "Pitch");
            requireInRange(options.rollOffMinDistance, 0.0f, 1.0e5f, "RollOffMinDistance");
            requireInRange(options.rollOffMaxDistance, 0.0f, 1.0e5f, "RollOffMaxDistance");
            if (options.position && (glm::any(glm::isnan(*options.position)) || glm::any(glm::isinf(*options.position))))
                throw std::invalid_argument("Position must be finite");
            if (!engineReady)
                return false;
            auto clip = clipFor(assetId);
            if (!clip)
                return false;
            auto voice = std::make_unique<audio::Voice>();
            voice->volume = options.volume;
            voice->pitch = options.pitch;
            voice->followTimeScale = options.affectedByTimeScale;
            voice->group = std::string{options.group};
            voice->rollOffMin = options.rollOffMinDistance;
            voice->rollOffMax = options.rollOffMaxDistance;
            voice->spatial = options.position.has_value();
            if (options.position)
                voice->position = *options.position;
            voice->gain = audibility(voice->volume, voice->group, voice->spatial, voice->position,
                                     voice->rollOffMin, voice->rollOffMax, currentListener());
            // Silent or out of earshot: not worth a voice.
            if (voice->gain <= 1.0e-4f)
                return false;
            if (voices.size() >= maxVoices) {
                audio::Voice *victim = makeRoom(false, voice->gain);
                if (victim == nullptr)
                    return false;
                steal(victim);
            }
            return begin(std::move(voice), std::move(clip), 0) != nullptr;
        }

        void stopAll() {
            while (!voices.empty())
                steal(voices.back().get());
        }

        void setMaxVoices(const std::size_t count) {
            maxVoices = std::clamp<std::size_t>(count, 1, kMaxVoiceLimit);
            while (voices.size() > maxVoices) {
                audio::Voice *victim = nullptr;
                for (const auto &entry : voices) {
                    // One-shots first, then the quietest.
                    const auto rank = [](const audio::Voice &voice) {
                        return std::tuple{voice.owner != nullptr, voice.gain, voice.serial};
                    };
                    if (victim == nullptr || rank(*entry) < rank(*victim))
                        victim = entry.get();
                }
                steal(victim);
            }
        }

        // ---- per frame ------------------------------------------------------

        void update(const float deltaSeconds) {
            if (suspended || !engineReady)
                return;
            const AudioListener listener = currentListener();
            const float timeScale = currentTimeScale();

            const std::vector<SoundInstance *> tracked = sounds;
            for (SoundInstance *sound : tracked) {
                if (!sound->autoplayPending_)
                    continue;
                sound->autoplayPending_ = false;
                sound->play();
            }

            // Parameters first, so the mix below already hears them.
            for (const auto &entry : voices) {
                if (const SoundInstance *owner = entry->owner)
                    fillFromSound(*entry, *owner);
                apply(*entry, listener, timeScale);
            }

            if (!hasDevice) {
                // No clock of its own: the mix runs in game time, in chunks.
                // A minute is the most one frame ever advances (a hitch).
                const float seconds = std::clamp(deltaSeconds, 0.0f, 60.0f);
                auto remaining = static_cast<std::size_t>(seconds * static_cast<float>(sampleRate()));
                constexpr std::size_t chunk = 16384;
                scratch.resize(std::min(remaining, chunk) * 2);
                while (remaining > 0) {
                    const std::size_t frames = std::min(remaining, chunk);
                    render(scratch.data(), frames);
                    remaining -= frames;
                }
            }

            std::vector<SoundInstance *> ended;
            for (std::size_t index = 0; index < voices.size();) {
                audio::Voice &voice = *voices[index];
                if (ma_sound_at_end(&voice.sound) == MA_TRUE && !voice.looped) {
                    if (SoundInstance *owner = voice.owner) {
                        owner->state_ = SoundInstance::State::Stopped;
                        owner->seconds_ = 0.0f;
                        ended.push_back(owner);
                    }
                    freeVoice(&voice);
                    continue;
                }
                ++index;
            }
            for (SoundInstance *sound : ended)
                // A handler may have destroyed or removed a later sound.
                if (std::ranges::find(sounds, sound) != sounds.end())
                    sound->Ended.fire();
        }

        std::size_t render(float *output, const std::size_t frames) {
            if (hasDevice || !engineReady || frames == 0)
                return 0;
            ma_uint64 read = 0;
            ma_engine_read_pcm_frames(&engine, output, frames, &read);
            // With nothing playing the graph has nothing to read and stops
            // short; what is left of the block is silence, not missing.
            std::fill(output + static_cast<std::size_t>(read) * 2, output + frames * 2, 0.0f);
            return frames;
        }

        [[nodiscard]] unsigned sampleRate() const {
            return engineReady ? ma_engine_get_sample_rate(&engine) : config.sampleRate;
        }

        AudioService &owner;
        World &world;
        AudioConfig config;
        ma_engine engine{};
        bool engineReady{};
        bool hasDevice{};
        bool suspended{};
        float master{1.0f};
        std::size_t maxVoices;
        std::uint64_t serial{};
        std::vector<std::unique_ptr<audio::Voice>> voices;
        std::vector<SoundInstance *> sounds;
        std::map<std::string, std::shared_ptr<const AudioClip>, std::less<>> clips;
        std::set<std::string, std::less<>> failedAssets;       // missing or not audio: not tried again
        std::set<std::string, std::less<>> unreadableAssets;   // reported, and tried again
        std::map<std::string, float, std::less<>> groups;
        const PositionalInstance *listenerOverride{};
        Event<Instance *>::Connection listenerDestroying;
        std::set<Instance *> movingWithinWorld;
        Event<Instance *, Instance *>::Connection reparenting;
        Event<Instance *, Instance *>::Connection added;
        Event<Instance *, Instance *>::Connection removing;
        AssetProvider assetProvider;
        ListenerProvider listenerProvider;
        TimeScaleProvider timeScaleProvider;
        DiagnosticHandler diagnosticHandler;
        std::vector<float> scratch;
    };

    AudioService::AudioService(World &world, AudioConfig config)
        : Service{"AudioService"}, impl_{std::make_unique<Impl>(*this, world, config)} {}

    AudioService::~AudioService() = default;

    bool AudioService::deviceAvailable() const noexcept { return impl_->hasDevice; }
    unsigned AudioService::sampleRate() const noexcept { return impl_->sampleRate(); }

    void AudioService::setAssetProvider(AssetProvider provider) { impl_->assetProvider = std::move(provider); }
    void AudioService::setListenerProvider(ListenerProvider provider) { impl_->listenerProvider = std::move(provider); }
    void AudioService::setTimeScaleProvider(TimeScaleProvider provider) { impl_->timeScaleProvider = std::move(provider); }
    void AudioService::setDiagnosticHandler(DiagnosticHandler handler) { impl_->diagnosticHandler = std::move(handler); }

    float AudioService::masterVolume() const noexcept { return impl_->master; }

    void AudioService::setMasterVolume(const float volume) {
        requireInRange(volume, 0.0f, 1.0f, "master volume");
        impl_->master = volume;
        if (impl_->engineReady)
            ma_engine_set_volume(&impl_->engine, volume);
    }

    float AudioService::groupVolume(const std::string_view group) const { return impl_->groupVolume(group); }

    void AudioService::setGroupVolume(const std::string_view group, const float volume) {
        requireInRange(volume, 0.0f, kMaxVolume, "group volume");
        if (group.empty())
            throw std::invalid_argument("group name must not be empty");
        impl_->groups[std::string{group}] = volume;
    }

    void AudioService::setListener(const PositionalInstance *listener) { impl_->setListener(listener); }
    AudioListener AudioService::listener() const { return impl_->currentListener(); }

    bool AudioService::preload(const std::string_view assetId) { return impl_->clipFor(assetId) != nullptr; }

    bool AudioService::playOneShot(const std::string_view assetId, const OneShotOptions &options) {
        return impl_->playOneShot(assetId, options);
    }

    void AudioService::forgetAssets() {
        impl_->clips.clear();
        impl_->failedAssets.clear();
        impl_->unreadableAssets.clear();
    }

    void AudioService::stopAll() { impl_->stopAll(); }
    std::size_t AudioService::maxVoices() const noexcept { return impl_->maxVoices; }
    void AudioService::setMaxVoices(const std::size_t count) { impl_->setMaxVoices(count); }
    std::size_t AudioService::activeVoices() const noexcept { return impl_->voices.size(); }

    void AudioService::update(const float deltaSeconds) { impl_->update(deltaSeconds); }

    void AudioService::setSuspended(const bool suspended) {
        if (impl_->suspended == suspended)
            return;
        impl_->suspended = suspended;
        if (impl_->hasDevice) {
            if (suspended)
                ma_engine_stop(&impl_->engine);
            else
                ma_engine_start(&impl_->engine);
        }
    }

    std::size_t AudioService::render(float *output, const std::size_t frames) {
        return impl_->render(output, frames);
    }

    void AudioService::start(SoundInstance &sound) { impl_->start(sound); }
    void AudioService::pause(SoundInstance &sound) { impl_->pause(sound); }
    void AudioService::stop(SoundInstance &sound) { impl_->stop(sound); }
    void AudioService::seek(SoundInstance &sound, const float seconds) { impl_->seek(sound, seconds); }
    void AudioService::untrack(SoundInstance &sound) { impl_->untrack(sound); }
    float AudioService::positionOf(const SoundInstance &sound) const { return impl_->positionOf(sound); }
    float AudioService::lengthOf(const SoundInstance &sound) const { return impl_->lengthOf(sound); }
}
