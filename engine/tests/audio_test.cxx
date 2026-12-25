#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "engine/audio/audio_assets.hxx"
#include "engine/audio/audio_decode.hxx"
#include "engine/audio/audio_math.hxx"
#include "engine/audio/audio_service.hxx"
#include "engine/audio/sound_instance.hxx"
#include "engine/core/world/world.hxx"
#include "engine/pack/game_pack.hxx"
#include "engine/project/asset_database.hxx"
#include "engine/platform/platform.hxx"
#include "engine/project/project.hxx"
#include "engine/reflection/reflection.hxx"
#include "engine/render/part_instance.hxx"
#include "engine/scene/scene_document.hxx"
#include "engine/scripting/luau_runtime.hxx"

namespace {
    namespace fs = std::filesystem;
    using namespace york::engine;

    void check(const bool condition, const std::string &message) {
        if (!condition)
            throw std::runtime_error(message);
    }

    bool near(const float value, const float expected, const float tolerance) {
        return std::abs(value - expected) <= tolerance;
    }

    template <typename Fn>
    bool throws(Fn &&fn) {
        try {
            fn();
        } catch (const std::exception &) {
            return true;
        }
        return false;
    }

    // A constant-level wav: every sample is `level`, so a mixed output's
    // amplitude is the product of the gains applied to it.
    std::string wav(const unsigned rate, const unsigned channels, const double seconds, const double level) {
        const auto frames = static_cast<std::uint32_t>(seconds * rate);
        std::string out;
        const auto u32 = [&out](const std::uint32_t value) { out.append(reinterpret_cast<const char *>(&value), 4); };
        const auto u16 = [&out](const std::uint16_t value) { out.append(reinterpret_cast<const char *>(&value), 2); };
        out += "RIFF";
        u32(36 + frames * channels * 2);
        out += "WAVEfmt ";
        u32(16);
        u16(1);
        u16(static_cast<std::uint16_t>(channels));
        u32(rate);
        u32(rate * channels * 2);
        u16(static_cast<std::uint16_t>(channels * 2));
        u16(16);
        out += "data";
        u32(frames * channels * 2);
        const auto sample = static_cast<std::int16_t>(level * 32767.0);
        for (std::uint32_t frame = 0; frame < frames * channels; ++frame)
            out.append(reinterpret_cast<const char *>(&sample), 2);
        return out;
    }

    std::string readFile(const fs::path &path) {
        std::ifstream file{path, std::ios::binary};
        check(static_cast<bool>(file), "cannot read " + path.string());
        return {std::istreambuf_iterator<char>{file}, {}};
    }

    // A World, a silent AudioService on it, and a fake asset store that
    // counts how often the service goes to it.
    struct Rig {
        World world;
        std::map<std::string, std::string> assets;
        int providerCalls{};
        std::vector<std::string> diagnostics;
        float timeScale{1.0f};
        std::unique_ptr<AudioService> audio;

        explicit Rig(AudioConfig config = {.backend = AudioBackend::Null}) {
            assets["dc"] = wav(48000, 1, 1.0, 0.5);
            assets["short"] = wav(48000, 1, 0.25, 0.5);
            assets["dc22"] = wav(22050, 1, 1.0, 0.5);
            assets["lvl2"] = wav(48000, 1, 1.0, 0.2);
            assets["lvl4"] = wav(48000, 1, 1.0, 0.4);
            assets["lvl6"] = wav(48000, 1, 1.0, 0.6);
            audio = std::make_unique<AudioService>(world, config);
            audio->setAssetProvider([this](std::string_view id) -> std::optional<std::string> {
                ++providerCalls;
                const auto found = assets.find(std::string{id});
                if (found == assets.end())
                    return std::nullopt;
                return found->second;
            });
            audio->setDiagnosticHandler([this](std::string_view message) { diagnostics.emplace_back(message); });
            audio->setTimeScaleProvider([this] { return timeScale; });
        }

        // Peak of each output channel over the next `frames` of the mix.
        std::pair<float, float> peaks(const std::size_t frames = 480) const {
            std::vector<float> mix(frames * 2);
            check(audio->render(mix.data(), frames) == frames, "render produced fewer frames than asked");
            float left = 0.0f;
            float right = 0.0f;
            for (std::size_t frame = 0; frame < frames; ++frame) {
                left = std::max(left, std::abs(mix[frame * 2]));
                right = std::max(right, std::abs(mix[frame * 2 + 1]));
            }
            return {left, right};
        }

        Part &addPart(const glm::vec3 position) {
            auto &part = static_cast<Part &>(world.addChild(std::make_unique<Part>()));
            part.setPosition(position);
            return part;
        }

        SoundInstance &addSound(Instance &parent, const std::string &asset) {
            auto &sound = static_cast<SoundInstance &>(parent.addChild(std::make_unique<SoundInstance>()));
            sound.setSoundAsset(asset);
            return sound;
        }
    };

    // ---- decoding -----------------------------------------------------------

    void testDecode() {
        const std::string tone = wav(8000, 1, 0.5, 0.25);
        const auto info = audio::probe(tone);
        check(info.channels == 1 && info.sampleRate == 8000 && info.frames == 4000, "wav header");
        const auto clip = audio::decode(tone, 8.0f);
        check(!clip->streamed && clip->pcm.size() == 4000 && clip->frames == 4000, "wav decodes in full");
        check(near(clip->pcm[100], 0.25f, 0.001f), "wav sample value");
        check(near(static_cast<float>(clip->durationSeconds()), 0.5f, 1e-4f), "wav duration");

        const auto stereo = audio::decode(wav(44100, 2, 0.1, 0.5), 8.0f);
        check(stereo->channels == 2 && stereo->pcm.size() == stereo->frames * 2, "stereo wav layout");

        // Past the limit a file is kept encoded and left to be streamed.
        const auto longClip = audio::decode(wav(8000, 1, 2.0, 0.5), 1.0f);
        check(longClip->streamed && longClip->pcm.empty() && !longClip->encoded.empty() && longClip->frames == 16000,
              "a long file streams");

        const fs::path data{YORK_AUDIO_TEST_DATA};
        for (const char *name : {"tone.flac", "tone.mp3", "tone.ogg"}) {
            const std::string bytes = readFile(data / name);
            const auto decoded = audio::decode(bytes, 8.0f);
            check(decoded->sampleRate == 44100, std::string{name} + " sample rate");
            // 0.3 s; mp3 pads its ends, so allow a few frames either way.
            check(decoded->frames > 12000 && decoded->frames < 15000, std::string{name} + " length");
            check(decoded->pcm.size() == decoded->frames * decoded->channels, std::string{name} + " pcm size");
            float peak = 0.0f;
            for (const float sample : decoded->pcm)
                peak = std::max(peak, std::abs(sample));
            check(peak > 0.05f && peak < 1.01f, std::string{name} + " is a tone, not silence");
        }
        check(audio::probe(readFile(data / "tone.ogg")).channels == 2, "ogg is stereo");
        check(audio::probe(readFile(data / "tone.mp3")).channels == 1, "mp3 is mono");

        check(throws([] { (void)audio::probe("this is not audio"); }), "garbage is rejected");
        check(throws([] { (void)audio::decode(std::string(100, '\0'), 8.0f); }), "zeros are rejected");
        check(throws([&tone] { (void)audio::decode(tone.substr(0, 20), 8.0f); }), "a truncated header is rejected");
    }

    // ---- math ---------------------------------------------------------------

    void testMath() {
        check(audio::distanceGain(0.0f, 4.0f, 80.0f) == 1.0f, "gain at the source");
        check(audio::distanceGain(4.0f, 4.0f, 80.0f) == 1.0f, "gain at RollOffMin");
        check(audio::distanceGain(80.0f, 4.0f, 80.0f) == 0.0f, "gain at RollOffMax");
        check(audio::distanceGain(500.0f, 4.0f, 80.0f) == 0.0f, "gain beyond RollOffMax");
        check(near(audio::distanceGain(20.0f, 4.0f, 80.0f), 4.0f / 20.0f * 60.0f / 76.0f, 1e-6f), "gain between");
        float previous = 1.0f;
        for (float distance = 4.5f; distance < 80.0f; distance += 0.5f) {
            const float gain = audio::distanceGain(distance, 4.0f, 80.0f);
            check(gain <= previous && gain >= 0.0f, "gain falls with distance");
            previous = gain;
        }
        // Max at or below Min is a hard cut at Min, never a division by zero.
        check(audio::distanceGain(3.0f, 4.0f, 2.0f) == 1.0f && audio::distanceGain(5.0f, 4.0f, 2.0f) == 0.0f,
              "inverted roll-off is a hard cut");

        const glm::vec3 origin{0.0f};
        const glm::vec3 right{1.0f, 0.0f, 0.0f};
        check(near(audio::panFor(origin, right, {10, 0, 0}), 1.0f, 1e-6f), "pan right");
        check(near(audio::panFor(origin, right, {-10, 0, 0}), -1.0f, 1e-6f), "pan left");
        check(near(audio::panFor(origin, right, {0, 0, -10}), 0.0f, 1e-6f), "pan ahead");
        check(near(audio::panFor(origin, right, {0.5f, 0, 0}), 0.5f, 1e-6f), "close sources pan less");
        check(audio::panFor(origin, right, origin) == 0.0f, "pan at the listener");
        check(near(audio::panFor({5, 0, 0}, right, {15, 0, 0}), 1.0f, 1e-6f), "pan is relative to the listener");
        // A listener turned around swaps the sides.
        check(near(audio::panFor(origin, {-1, 0, 0}, {10, 0, 0}), -1.0f, 1e-6f), "pan follows listener orientation");

        for (const float pan : {-1.0f, -0.5f, 0.0f, 0.3f, 1.0f}) {
            // Linear pan: loud channel (1 + p), quiet channel (1 - p).
            const float comp = audio::panCompensation(pan);
            const float power = comp * comp * ((1 + pan) * (1 + pan) + (1 - pan) * (1 - pan));
            check(near(power, 2.0f, 1e-5f), "pan compensation keeps power constant");
        }

        check(audio::effectivePitch(1.0f, 0.5f, true) == 0.5f, "time scale slows pitch");
        check(audio::effectivePitch(1.0f, 0.5f, false) == 1.0f, "time scale can be ignored");
        check(audio::effectivePitch(2.0f, 0.25f, true) == 0.5f, "pitch and time scale multiply");
        check(audio::effectivePitch(1.0f, 0.0f, true) == audio::kMinPitch, "time scale 0 is clamped");
        check(audio::effectivePitch(8.0f, 16.0f, true) == audio::kMaxPitch, "extreme pitch is clamped");
    }

    // ---- one-shots ----------------------------------------------------------

    void testOneShots() {
        Rig rig;
        check(!rig.audio->deviceAvailable(), "the null backend has no device");
        check(rig.audio->sampleRate() == 48000, "null backend rate");

        // 2D at volume 0.8: both ears get 0.5 * 0.8.
        check(rig.audio->playOneShot("dc", {.volume = 0.8f}), "2D one-shot starts");
        check(rig.audio->activeVoices() == 1, "one voice");
        auto [left, right] = rig.peaks();
        check(near(left, 0.4f, 0.005f) && near(right, 0.4f, 0.005f), "2D one-shot level");

        // Groups and master scale the level.
        rig.audio->setGroupVolume("SFX", 0.5f);
        check(rig.audio->groupVolume("SFX") == 0.5f && rig.audio->groupVolume("Other") == 1.0f, "group volume");
        rig.audio->stopAll();
        check(rig.audio->activeVoices() == 0, "stopAll");
        check(rig.audio->playOneShot("dc", {.group = "SFX"}), "grouped one-shot");
        std::tie(left, right) = rig.peaks();
        check(near(left, 0.25f, 0.005f), "group volume scales the level");
        rig.audio->setMasterVolume(0.5f);
        rig.audio->update(0.0f);
        std::tie(left, right) = rig.peaks();
        check(near(left, 0.125f, 0.005f), "master volume scales the level");
        rig.audio->setMasterVolume(1.0f);
        check(throws([&rig] { rig.audio->setMasterVolume(1.5f); }), "master volume above 1 is rejected");
        check(throws([&rig] { rig.audio->setGroupVolume("", 1.0f); }), "unnamed group is rejected");

        // Voices end by themselves, in game time.
        rig.audio->stopAll();
        check(rig.audio->playOneShot("short"), "short one-shot");
        rig.audio->update(0.2f);
        check(rig.audio->activeVoices() == 1, "still playing at 0.2 s of 0.25 s");
        rig.audio->update(0.1f);
        check(rig.audio->activeVoices() == 0, "ended after 0.3 s");

        // 3D: attenuation by distance (front, so pan stays centered).
        const auto level = [&rig](const glm::vec3 position, const float min = 4.0f, const float max = 80.0f) {
            rig.audio->stopAll();
            check(rig.audio->playOneShot("dc", {.position = position, .rollOffMinDistance = min,
                                                .rollOffMaxDistance = max}), "3D one-shot starts");
            return rig.peaks();
        };
        std::tie(left, right) = level({0, 0, -4});
        check(near(left, 0.5f, 0.005f) && near(right, 0.5f, 0.005f), "full volume inside RollOffMin");
        std::tie(left, right) = level({0, 0, -20});
        const float expected = 0.5f * audio::distanceGain(20.0f, 4.0f, 80.0f);
        check(near(left, expected, 0.003f) && near(right, expected, 0.003f), "attenuated at 20 m");
        std::tie(left, right) = level({0, 0, -50});
        check(left < expected && left > 0.0f, "quieter further away");
        check(!rig.audio->playOneShot("dc", {.position = glm::vec3{0, 0, -80}}), "beyond RollOffMax is not started");
        check(!rig.audio->playOneShot("dc", {.volume = 0.0f}), "silent one-shots are not started");

        // 3D: panning from the listener (default listener is the origin facing -Z, right +X).
        std::tie(left, right) = level({10, 0, 0}, 100.0f, 200.0f);
        check(left < 0.001f && right > 0.6f, "source on the right is heard on the right");
        const float sidePower = left * left + right * right;
        std::tie(left, right) = level({-10, 0, 0}, 100.0f, 200.0f);
        check(right < 0.001f && left > 0.6f, "source on the left is heard on the left");
        std::tie(left, right) = level({0, 0, -10}, 100.0f, 200.0f);
        check(near(left, right, 0.001f), "source ahead is centered");
        check(near(left * left + right * right, sidePower, 0.03f), "panning keeps total power equal");

        // The listener can be moved onto another instance.
        auto &head = rig.addPart({100, 0, 0});
        rig.audio->setListener(&head);
        check(near(rig.audio->listener().position.x, 100.0f, 1e-4f), "listener follows the instance");
        std::tie(left, right) = level({110, 0, 0}, 100.0f, 200.0f);
        check(right > 0.6f && left < 0.001f, "panning is relative to the listener");
        head.destroy();
        check(rig.audio->listener().position == glm::vec3{0.0f}, "a destroyed listener is forgotten");

        // Bad inputs and bad assets.
        check(!rig.audio->playOneShot("missing"), "unknown asset is not started");
        check(!rig.audio->playOneShot("missing"), "unknown asset stays unknown");
        check(rig.diagnostics.size() == 1 && rig.diagnostics[0].find("missing") != std::string::npos,
              "a failed asset is reported once");
        rig.assets["broken"] = "RIFF....not audio at all";
        check(!rig.audio->playOneShot("broken") && !rig.audio->preload("broken"), "undecodable asset");
        check(rig.diagnostics.size() == 2, "undecodable asset is reported once");
        check(throws([&rig] { (void)rig.audio->playOneShot("dc", {.volume = -1.0f}); }), "negative volume");
        check(throws([&rig] { (void)rig.audio->playOneShot("dc", {.pitch = 0.0f}); }), "zero pitch");
        check(throws([&rig] { (void)rig.audio->playOneShot("dc", {.position = glm::vec3{NAN, 0, 0}}); }), "NaN position");

        // Forgetting assets lets a fixed asset load again.
        rig.assets["broken"] = wav(48000, 1, 0.1, 0.5);
        check(!rig.audio->preload("broken"), "failure is remembered");
        rig.audio->forgetAssets();
        check(rig.audio->preload("broken"), "forgotten failure is retried");
    }

    // Many short impact sounds per second must neither read nor decode again.
    void testOneShotCost() {
        Rig rig;
        check(rig.audio->preload("short"), "preload");
        check(rig.providerCalls == 1, "preload reads once");
        constexpr int plays = 5000;
        int started = 0;
        const auto begin = std::chrono::steady_clock::now();
        for (int play = 0; play < plays; ++play) {
            started += rig.audio->playOneShot("short", {.position = glm::vec3{static_cast<float>(play % 7), 0, -3},
                                                        .pitch = 0.9f + 0.0001f * static_cast<float>(play % 100)})
                           ? 1 : 0;
            if (play % 50 == 49)
                rig.audio->update(1.0f / 60.0f);
        }
        const double microseconds = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - begin)
                                        .count() / plays;
        std::cout << "AudioTest: " << plays << " one-shots, " << started << " started, " << microseconds
                  << " us each (including a mixed frame every 50)\n";
        check(rig.providerCalls == 1, "5000 plays never went back to the asset store");
        check(started > 100, "plenty started");
        check(rig.audio->activeVoices() <= rig.audio->maxVoices(), "never above the voice limit");
        check(microseconds < 400.0, "a one-shot costs well under half a millisecond");
    }

    // ---- voices -------------------------------------------------------------

    void testVoiceLimit() {
        Rig rig{{.backend = AudioBackend::Null, .maxVoices = 2}};
        check(rig.audio->maxVoices() == 2, "voice limit from config");
        check(rig.audio->playOneShot("dc", {.volume = 0.3f}), "A");
        check(rig.audio->playOneShot("dc", {.volume = 0.6f}), "B");
        check(near(rig.peaks().first, 0.45f, 0.01f), "A and B together");
        // C is louder than everything: it takes the quietest voice (A).
        check(rig.audio->playOneShot("dc", {.volume = 0.9f}), "C steals");
        check(rig.audio->activeVoices() == 2, "still two voices");
        check(near(rig.peaks().first, 0.75f, 0.01f), "A was the one cut (B + C remain)");
        // D is quieter than both: it loses.
        check(!rig.audio->playOneShot("dc", {.volume = 0.5f}), "D is dropped");
        check(near(rig.peaks().first, 0.75f, 0.01f), "D did not disturb B and C");
        // E is louder than B only.
        check(rig.audio->playOneShot("dc", {.volume = 0.7f}), "E steals");
        check(near(rig.peaks().first, 0.8f, 0.01f), "B was the one cut (C + E remain)");

        // Lowering the limit cuts voices, quietest first.
        rig.audio->setMaxVoices(1);
        check(rig.audio->activeVoices() == 1 && rig.audio->maxVoices() == 1, "lowering the limit cuts voices");
        check(near(rig.peaks().first, 0.45f, 0.01f), "the quieter voice (E) was cut, C remains");
        rig.audio->setMaxVoices(2);

        // Equal loudness: the oldest goes. The clips differ in level to tell who is left.
        rig.audio->stopAll();
        check(rig.audio->playOneShot("lvl2", {.volume = 0.5f}), "older");
        check(rig.audio->playOneShot("lvl6", {.volume = 0.5f}), "newer");
        check(rig.audio->playOneShot("lvl4", {.volume = 0.5f}), "newest steals the oldest");
        check(near(rig.peaks().first, (0.6f + 0.4f) * 0.5f, 0.01f), "the older of two equals was cut");

        rig.audio->setMaxVoices(1);
        check(near(rig.peaks().first, 0.2f, 0.01f), "equal loudness: the older voice was cut on a lower limit");
        rig.audio->setMaxVoices(100000);
        check(rig.audio->maxVoices() == 128, "limit is capped");

        // Sound instances outrank one-shots.
        Rig crowded{{.backend = AudioBackend::Null, .maxVoices = 2}};
        check(crowded.audio->playOneShot("dc", {.volume = 0.9f}) && crowded.audio->playOneShot("dc", {.volume = 0.9f}),
              "two loud one-shots");
        auto &first = crowded.addSound(crowded.world, "dc");
        first.setVolume(0.1f);
        first.play();
        check(first.playing() && crowded.audio->activeVoices() == 2, "a Sound cuts a louder one-shot");
        auto &second = crowded.addSound(crowded.world, "dc");
        second.setVolume(0.05f);
        second.play();
        check(second.playing(), "a second Sound cuts the other one-shot");
        auto &third = crowded.addSound(crowded.world, "dc");
        third.setVolume(0.01f);
        third.play();
        check(!third.playing(), "a Sound quieter than every playing Sound loses");
        check(first.playing() && second.playing(), "and disturbs none");
        auto &fourth = crowded.addSound(crowded.world, "dc");
        fourth.setVolume(0.5f);
        int ended = 0;
        auto connection = second.Ended.connect([&ended] { ++ended; });
        fourth.play();
        check(fourth.playing() && !second.playing() && first.playing(), "a louder Sound cuts the quietest Sound");
        check(ended == 0, "a cut Sound does not fire Ended");
        check(!crowded.audio->playOneShot("dc", {.volume = 1.0f}), "one-shots can never cut Sounds");
    }

    // ---- Sound instances ----------------------------------------------------

    void testSoundInstance() {
        Rig rig;
        auto &part = rig.addPart({0, 0, 0});
        auto &sound = rig.addSound(part, "dc");

        check(!sound.playing() && !sound.paused() && sound.timePosition() == 0.0f, "starts stopped");
        check(throws([&sound] { sound.setVolume(11.0f); }) && throws([&sound] { sound.setVolume(NAN); }) &&
                  throws([&sound] { sound.setPitch(0.0f); }) && throws([&sound] { sound.setTimePosition(-1.0f); }) &&
                  throws([&sound] { sound.setRollOffMinDistance(-1.0f); }),
              "setters reject bad values");

        int ended = 0;
        const auto connection = sound.Ended.connect([&ended] { ++ended; });
        sound.play();
        check(sound.playing() && rig.audio->activeVoices() == 1, "play");
        check(near(sound.timeLength(), 1.0f, 0.001f), "length");
        rig.audio->update(0.25f);
        check(near(sound.timePosition(), 0.25f, 0.02f), "position advances in game time");

        // Pause keeps the position and frees the voice.
        sound.pause();
        check(!sound.playing() && sound.paused() && rig.audio->activeVoices() == 0, "pause frees the voice");
        check(near(sound.timePosition(), 0.25f, 0.02f), "pause keeps the position");
        rig.audio->update(2.0f);
        check(ended == 0 && sound.paused(), "a paused sound does not end");
        sound.play();
        check(sound.playing() && near(sound.timePosition(), 0.25f, 0.02f), "resume continues where it stopped");
        rig.audio->update(0.7f);
        check(sound.playing() && ended == 0, "not yet at the end");
        rig.audio->update(0.1f);
        check(!sound.playing() && ended == 1 && sound.timePosition() == 0.0f, "ended once, back at 0");
        rig.audio->update(1.0f);
        check(ended == 1, "Ended does not repeat");

        // Stop is not an end.
        sound.play();
        rig.audio->update(0.2f);
        sound.stop();
        check(!sound.playing() && !sound.paused() && sound.timePosition() == 0.0f && rig.audio->activeVoices() == 0,
              "stop rewinds");
        rig.audio->update(2.0f);
        check(ended == 1, "stop does not fire Ended");

        // Seeking.
        sound.setTimePosition(0.9f);
        check(near(sound.timePosition(), 0.9f, 1e-4f), "position of a stopped sound");
        sound.play();
        check(near(sound.timePosition(), 0.9f, 0.02f), "play starts at TimePosition");
        sound.setTimePosition(0.5f);
        check(near(sound.timePosition(), 0.5f, 0.02f), "seek while playing");
        rig.audio->update(0.45f);
        check(sound.playing(), "0.5 s of 1 s left after seeking to 0.5");
        rig.audio->update(0.1f);
        check(!sound.playing() && ended == 2, "ended after the seek");

        // Looping never ends; the position wraps.
        sound.setLooped(true);
        sound.play();
        rig.audio->update(2.5f);
        check(sound.playing() && ended == 2, "a looping sound keeps playing");
        check(sound.timePosition() < 1.0f, "the position wraps");
        sound.setLooped(false);
        rig.audio->update(1.1f);
        check(!sound.playing() && ended == 3, "clearing Looped lets it finish");

        // Changing the asset stops playback.
        rig.assets["other"] = wav(48000, 1, 0.5, 0.5);
        sound.play();
        sound.setSoundAsset("other");
        check(!sound.playing() && rig.audio->activeVoices() == 0, "changing SoundAsset stops");
        sound.play();
        check(near(sound.timeLength(), 0.5f, 0.001f), "new asset's length");

        // No asset, unknown asset: nothing plays, nothing throws.
        sound.setSoundAsset("");
        sound.play();
        check(!sound.playing(), "no asset, no sound");
        sound.setSoundAsset("missing");
        sound.play();
        check(!sound.playing(), "unknown asset, no sound");
        sound.setSoundAsset("dc");

        // Leaving the World stops it; being destroyed stops it; neither ends it.
        sound.play();
        const int endedBefore = ended;
        auto detached = rig.world.removeChild(part);
        check(!sound.playing() && rig.audio->activeVoices() == 0, "leaving the World stops the sound");
        sound.play();
        check(!sound.playing(), "a Sound outside the World cannot play");
        rig.world.addChild(std::move(detached));
        sound.play();
        check(sound.playing(), "back in the World it plays again");
        sound.destroy();
        check(rig.audio->activeVoices() == 0 && ended == endedBefore, "destroyed sounds stop without Ended");
        connection.disconnect();
    }

    void testSoundPlacement() {
        Rig rig;
        auto &near_ = rig.addPart({0, 0, -10});
        auto &sound = rig.addSound(near_, "dc");
        sound.setLooped(true);
        sound.setRollOffMinDistance(100.0f);
        sound.setRollOffMaxDistance(200.0f);
        sound.play();
        rig.audio->update(0.0f);
        auto [left, right] = rig.peaks();
        check(near(left, right, 0.001f) && left > 0.4f, "ahead: centered");

        // A 3D Sound follows its Part.
        near_.setPosition({10, 0, 0});
        rig.audio->update(0.0f);
        std::tie(left, right) = rig.peaks();
        check(left < 0.001f && right > 0.6f, "Part moved right: heard right");
        near_.setPosition({-10, 0, 0});
        rig.audio->update(0.0f);
        std::tie(left, right) = rig.peaks();
        check(right < 0.001f && left > 0.6f, "Part moved left: heard left");

        // Reparenting to another Part inside the World keeps it playing, at the new Part's place.
        auto &other = rig.addPart({10, 0, 0});
        other.reparentChild(sound);
        check(sound.playing(), "moving within the World does not stop a sound");
        rig.audio->update(0.0f);
        std::tie(left, right) = rig.peaks();
        check(left < 0.001f && right > 0.6f, "follows the new parent");

        // Under the World directly it is 2D.
        rig.world.reparentChild(sound);
        check(sound.playing(), "moved to the World, still playing");
        rig.audio->update(0.0f);
        std::tie(left, right) = rig.peaks();
        check(near(left, right, 0.001f) && near(left, 0.5f, 0.01f), "2D when nothing positional is above it");

        // Distance through the Part's own roll-off.
        auto &far_ = rig.addPart({0, 0, -40});
        auto &distant = rig.addSound(far_, "dc");
        distant.setLooped(true);
        distant.setRollOffMinDistance(10.0f);
        distant.setRollOffMaxDistance(100.0f);
        sound.stop();
        distant.play();
        rig.audio->update(0.0f);
        std::tie(left, right) = rig.peaks();
        check(near(left, 0.5f * audio::distanceGain(40.0f, 10.0f, 100.0f), 0.003f), "Sound roll-off distances apply");

        // Volume and group are live.
        distant.setVolume(0.5f);
        rig.audio->setGroupVolume("Music", 0.5f);
        distant.setGroup("Music");
        rig.audio->update(0.0f);
        std::tie(left, right) = rig.peaks();
        check(near(left, 0.25f * 0.5f * audio::distanceGain(40.0f, 10.0f, 100.0f), 0.003f), "Volume and Group are live");
    }

    void testAutoplayAndSuspend() {
        Rig rig;
        auto &autoplay = rig.addSound(rig.world, "dc");
        autoplay.setAutoplay(true);
        // Added before the service ever updates: not playing until the game runs.
        // (Tracking happens on add; Autoplay is applied by update.)
        check(!autoplay.playing(), "autoplay waits for the game to run");
        rig.audio->setSuspended(true);
        rig.audio->update(0.1f);
        check(!autoplay.playing(), "nothing starts while suspended");
        rig.audio->setSuspended(false);
        rig.audio->update(0.1f);
        check(autoplay.playing(), "autoplay starts on the first update");
        autoplay.stop();
        rig.audio->update(0.1f);
        check(!autoplay.playing(), "autoplay starts once");

        // Suspension holds time still.
        auto &sound = rig.addSound(rig.world, "dc");
        sound.play();
        rig.audio->update(0.3f);
        rig.audio->setSuspended(true);
        rig.audio->update(5.0f);
        check(sound.playing() && near(sound.timePosition(), 0.3f, 0.02f), "suspended time does not pass");
        rig.audio->setSuspended(false);
        rig.audio->update(0.2f);
        check(near(sound.timePosition(), 0.5f, 0.02f), "time resumes");
    }

    void testTimeScalePitch() {
        Rig rig;
        auto &follows = rig.addSound(rig.world, "dc");
        auto &music = rig.addSound(rig.world, "dc");
        music.setAffectedByTimeScale(false);
        rig.timeScale = 0.5f;
        follows.play();
        music.play();
        rig.audio->update(0.5f);
        check(near(follows.timePosition(), 0.25f, 0.02f), "pitch follows a slower time scale");
        check(near(music.timePosition(), 0.5f, 0.02f), "music ignores it");
        rig.timeScale = 2.0f;
        rig.audio->update(0.25f);
        check(near(follows.timePosition(), 0.75f, 0.02f), "and a faster one");
        // Slowed again: the music (1.05 s into a 1 s file) has ended, the other
        // is at 0.75 + 0.15 = 0.9 s and still going.
        rig.timeScale = 0.5f;
        rig.audio->update(0.3f);
        check(!music.playing() && follows.playing(), "music has ended, the other has not");

        // Sound.Pitch, at normal speed.
        rig.timeScale = 1.0f;
        follows.stop();
        follows.setPitch(2.0f);
        follows.play();
        rig.audio->update(0.25f);
        check(near(follows.timePosition(), 0.5f, 0.02f), "Pitch 2 plays twice as fast");

        // One-shots: a 1 s clip at pitch 2 is gone after 0.55 s, at time scale 0.5 it is not.
        rig.audio->stopAll();
        rig.timeScale = 1.0f;
        (void)rig.audio->playOneShot("dc", {.pitch = 2.0f});
        rig.audio->update(0.55f);
        check(rig.audio->activeVoices() == 0, "one-shot pitch speeds playback");
        rig.timeScale = 0.5f;
        (void)rig.audio->playOneShot("dc");
        (void)rig.audio->playOneShot("dc", {.affectedByTimeScale = false});
        rig.audio->update(1.05f);
        check(rig.audio->activeVoices() == 1, "only the one-shot following the time scale is still going");
        rig.timeScale = 0.0f;
        rig.audio->update(1.0f);
        check(rig.audio->activeVoices() == 1, "time scale 0 slows to the minimum pitch, not a crash");
    }

    void testStreamingAndRates() {
        Rig rig{{.backend = AudioBackend::Null, .streamAfterSeconds = 0.5f}};
        rig.assets["long"] = wav(48000, 1, 2.0, 0.5);
        check(rig.audio->preload("long"), "long clip loads");
        auto &sound = rig.addSound(rig.world, "long");
        sound.play();
        check(near(sound.timeLength(), 2.0f, 0.001f), "streamed clip length");
        auto [left, right] = rig.peaks();
        check(near(left, 0.5f, 0.01f) && near(right, 0.5f, 0.01f), "streamed clip is audible");
        rig.audio->update(1.0f);
        check(sound.playing() && near(sound.timePosition(), 1.0f, 0.02f), "streamed position");
        sound.setTimePosition(1.9f);
        rig.audio->update(0.2f);
        check(!sound.playing(), "streamed clip ends");
        // Streamed clips loop too.
        sound.setLooped(true);
        sound.play();
        rig.audio->update(3.0f);
        check(sound.playing(), "streamed clip loops");
        check(rig.providerCalls == 1, "the encoded file was read once");

        // Sample rates other than the mixing rate play at the right speed.
        rig.audio->stopAll();
        check(rig.audio->playOneShot("dc22"), "22.05 kHz clip");
        rig.audio->update(0.9f);
        check(rig.audio->activeVoices() == 1, "22.05 kHz clip lasts a second");
        rig.audio->update(0.2f);
        check(rig.audio->activeVoices() == 0, "and ends at one second");
        // Real formats play too.
        const fs::path data{YORK_AUDIO_TEST_DATA};
        for (const char *name : {"tone.flac", "tone.mp3", "tone.ogg"}) {
            rig.assets[name] = readFile(data / name);
            check(rig.audio->playOneShot(name), std::string{name} + " plays");
            auto [l, r] = rig.peaks();
            check(std::max(l, r) > 0.05f, std::string{name} + " is audible");
            rig.audio->update(0.5f);
            check(rig.audio->activeVoices() == 0, std::string{name} + " ends");
        }
    }

    // A read that fails is tried again; what is missing or not audio is not.
    void testReadFailures() {
        Rig rig;
        rig.assets["noise"] = "this is not audio";
        bool unplugged = true;
        rig.audio->setAssetProvider([&](std::string_view id) -> std::optional<std::string> {
            ++rig.providerCalls;
            if (unplugged)
                throw std::runtime_error("the drive is gone");
            const auto found = rig.assets.find(std::string{id});
            return found != rig.assets.end() ? std::optional{found->second} : std::nullopt;
        });
        check(!rig.audio->playOneShot("dc") && !rig.audio->playOneShot("dc"), "an unreadable sound does not play");
        check(rig.providerCalls == 2 && rig.diagnostics.size() == 1, "each play tries again, reported once");
        unplugged = false;
        check(rig.audio->playOneShot("dc"), "it plays once it can be read");
        check(rig.providerCalls == 3 && rig.diagnostics.size() == 1, "and says nothing more");
        for (const char *bad : {"nowhere", "noise"}) {
            const int calls = rig.providerCalls;
            check(!rig.audio->playOneShot(bad) && !rig.audio->playOneShot(bad), "a bad sound does not play");
            check(rig.providerCalls == calls + 1, "missing or invalid audio is not tried again");
        }
        check(rig.diagnostics.size() == 3, "each of those is reported once");
    }

    void testFailSoft() {
        // Asking for the system device on a machine (or test run) without one,
        // or with YORK_AUDIO=null, must give a working silent service.
        World world;
        AudioService audio{world, {.backend = AudioBackend::Auto}};
        std::vector<std::string> messages;
        audio.setDiagnosticHandler([&messages](std::string_view message) { messages.emplace_back(message); });
        check(!audio.deviceAvailable(), "YORK_AUDIO=null keeps tests off the speakers");
        check(!audio.playOneShot("anything") && audio.activeVoices() == 0, "no assets, no sound, no crash");
        check(messages.size() == 1, "no provider is reported once");
        audio.update(0.016f);
        audio.setSuspended(true);
        audio.setSuspended(false);
        audio.stopAll();
        float mix[8]{};
        check(audio.render(mix, 4) == 4, "silent backend can be rendered");
    }

    // ---- reflection and scenes ------------------------------------------------

    void testReflectionAndScenes() {
        using reflection::PropertyValue;
        using reflection::Registry;
        const auto *info = Registry::instance().find("Sound");
        check(info != nullptr && info->insertCategory == "Audio" && static_cast<bool>(info->create), "Sound is reflected");
        const reflection::PropertyContext context;

        World world;
        auto &part = static_cast<Part &>(world.addChild(Registry::instance().create("Part")));
        auto sound = Registry::instance().create("Sound");
        check(sound->name() == "Sound", "default name");
        const auto set = [&](const std::string_view name, PropertyValue value) {
            const auto *property = Registry::instance().property(*sound, name);
            check(property != nullptr && !property->readOnly(), "no settable property " + std::string{name});
            property->set(*sound, value, context);
        };
        set("SoundAsset", std::string{"3f1b0c1e"});
        set("Volume", 0.7);
        set("Pitch", 1.3);
        set("Looped", true);
        set("Group", std::string{"Music"});
        set("AffectedByTimeScale", false);
        set("Autoplay", true);
        set("RollOffMinDistance", 3.0);
        set("RollOffMaxDistance", 60.0);
        check(throws([&] { set("Volume", 99.0); }) && throws([&] { set("Looped", 1.0); }), "bad property values are rejected");
        check(Registry::instance().property(*sound, "Playing")->readOnly(), "Playing is read only");
        part.addChild(std::move(sound));

        const std::string json = scene::serialize(world, context, [](const Instance &) { return false; });
        check(json.find("\"Sound\"") != std::string::npos && json.find("3f1b0c1e") != std::string::npos, "scene has the Sound");
        check(json.find("Playing") == std::string::npos && json.find("TimePosition") == std::string::npos,
              "runtime state is not saved");

        World loaded;
        auto parsed = scene::parse(json, context);
        check(parsed.warnings.empty(), "scene loads without warnings");
        scene::replaceWorldContent(loaded, std::move(parsed), context, [](const Instance &) { return false; });
        SoundInstance *back = nullptr;
        for (Instance *instance : loaded.descendants())
            if (auto *candidate = dynamic_cast<SoundInstance *>(instance))
                back = candidate;
        check(back != nullptr && back->parent() != nullptr, "Sound survives the scene round trip under its Part");
        check(back->soundAsset() == "3f1b0c1e" && near(back->volume(), 0.7f, 1e-6f) && near(back->pitch(), 1.3f, 1e-6f) &&
                  back->looped() && back->group() == "Music" && !back->affectedByTimeScale() && back->autoplay() &&
                  near(back->rollOffMinDistance(), 3.0f, 1e-6f) && near(back->rollOffMaxDistance(), 60.0f, 1e-6f),
              "every Sound property round-trips");

        // A scene loaded into a World that has an audio service: Autoplay starts when the game runs.
        Rig rig;
        rig.assets["3f1b0c1e"] = wav(48000, 1, 0.5, 0.5);
        auto parsedAgain = scene::parse(json, context);
        scene::replaceWorldContent(rig.world, std::move(parsedAgain), context, [](const Instance &) { return false; });
        rig.audio->update(0.1f);
        bool anyPlaying = false;
        for (Instance *instance : rig.world.descendants())
            if (auto *candidate = dynamic_cast<SoundInstance *>(instance))
                anyPlaying = anyPlaying || candidate->playing();
        check(anyPlaying, "an Autoplay Sound from a scene plays when the game runs");
        // Replacing the content destroys the Sound and its voice.
        scene::replaceWorldContent(rig.world, scene::parse(scene::serialize(loaded, context, [](const Instance &) { return false; }), context),
                                   context, [](const Instance &) { return false; });
        check(rig.audio->activeVoices() == 0, "replacing the content stops its Sounds");
    }

    // ---- assets from a project and from a pack --------------------------------

    void testProjectAndPack() {
        const fs::path root = fs::temp_directory_path() / "york-audio-test-project";
        fs::remove_all(root);
        const Project project = ProjectManager::create(root, "AudioTest");
        {
            std::ofstream{root / "assets/source/hit.wav", std::ios::binary} << wav(48000, 1, 0.5, 0.5);
            std::ofstream{root / "assets/source/bad.wav", std::ios::binary} << "RIFF not really a wav file";
        }
        const AssetDatabase database{project};
        const AssetRecord hit = database.registerSource("assets/source/hit.wav");
        const AssetRecord bad = database.registerSource("assets/source/bad.wav");
        check(hit.type == "audio" && bad.type == "audio", "audio files are audio assets");
        database.inspect(hit);
        check(throws([&] { database.inspect(bad); }), "a broken audio file fails inspection");

        // Loose project: the locator names the file.
        World looseWorld;
        AudioService loose{looseWorld, {.backend = AudioBackend::Null}};
        loose.setAssetProvider(audio::fileProvider([&database, &project](std::string_view id) -> std::optional<fs::path> {
            const auto record = database.find(id);
            if (!record)
                return std::nullopt;
            return project.resolve(record->source);
        }));
        std::vector<std::string> messages;
        loose.setDiagnosticHandler([&messages](std::string_view message) { messages.emplace_back(message); });
        check(loose.preload(hit.id), "a loose asset loads by ID");
        check(loose.playOneShot(hit.id), "and plays");
        check(!loose.preload("00000000-0000-4000-8000-000000000000"), "an unknown ID does not load");
        check(!loose.preload(bad.id) && messages.size() == 2, "a broken file is reported, not fatal");

        // Packed game: the builder stores each audio asset as "audio/<id>".
        pack::GamePack gamePack;
        gamePack.put(std::string{pack::kAudioPrefix} + hit.id, readFile(root / "assets/source/hit.wav"));
        const fs::path packFile = fs::temp_directory_path() / "york-audio-test.ypak";
        gamePack.writeTo(packFile, 0x5EEDull);
        const auto readBack = pack::GamePack::readFrom(packFile);
        check(readBack.has_value(), "pack reads back");
        World packedWorld;
        AudioService packed{packedWorld, {.backend = AudioBackend::Null}};
        packed.setAssetProvider(audio::packProvider(std::make_shared<const pack::GamePack>(*readBack)));
        packed.setDiagnosticHandler([](std::string_view) {});
        check(packed.preload(hit.id), "a packed asset loads by the same ID");
        fs::remove(packFile);   // its entries are read from it when they are wanted
        check(packed.playOneShot(hit.id), "and plays");
        auto &sound = static_cast<SoundInstance &>(packedWorld.addChild(std::make_unique<SoundInstance>()));
        sound.setSoundAsset(hit.id);
        sound.play();
        check(sound.playing() && near(sound.timeLength(), 0.5f, 0.001f), "a Sound plays from the pack");
        std::vector<float> mix(2 * 480);
        check(packed.render(mix.data(), 480) == 480 && std::abs(mix[100]) > 0.4f, "packed audio is audible");
        check(!packed.preload("00000000-0000-4000-8000-000000000000"), "an ID missing from the pack does not load");
        fs::remove_all(root);
    }

    // ---- Luau ---------------------------------------------------------------

    void testLuau() {
        Rig rig;
        LuauRuntime runtime{rig.world};
        runtime.setAudio(*rig.audio);
        const std::string diagnostic = runtime.execute(R"(
            local audio = game.AudioService
            local out = {}
            local function note(label, ok) out[#out + 1] = label .. "=" .. tostring(ok) end
            note("alias", audio == game.Audio)
            note("service", game:GetService("AudioService") == audio)
            note("device", audio:IsDeviceAvailable() == false)

            audio:SetGroupVolume("SFX", 0.5)
            note("group", audio:GetGroupVolume("SFX") == 0.5)
            audio:SetMasterVolume(0.9)
            note("master", math.abs(audio:GetMasterVolume() - 0.9) < 1e-6)
            audio:SetMaxVoices(16)
            note("voices", audio:GetMaxVoices() == 16)

            note("oneshot", audio:PlayOneShot("dc", {
                Position = Vector3.new(1, 0, 0), Volume = 0.5, Pitch = 1.2, RollOffMinDistance = 2,
                RollOffMaxDistance = 50, Group = "SFX", AffectedByTimeScale = false,
            }))
            note("plain", audio:PlayOneShot("dc"))
            note("active", audio:GetActiveVoices() == 2)
            note("unknown", audio:PlayOneShot("missing") == false)
            note("badkey", not pcall(function() audio:PlayOneShot("dc", { Volumee = 1 }) end))
            note("badvalue", not pcall(function() audio:PlayOneShot("dc", { Volume = 11 }) end))
            note("badtype", not pcall(function() audio:PlayOneShot("dc", { Position = 3 }) end))
            note("preload", audio:Preload("dc") and not audio:Preload("nope"))
            note("badmaster", not pcall(function() audio:SetMasterVolume(2) end))
            audio:StopAll()
            note("stopall", audio:GetActiveVoices() == 0)

            local part = Instance.new("Part")
            part.Parent = game.World
            local s = Instance.new("Sound")
            s.Name = "Bang"
            s.SoundAsset = "short"
            s.Volume = 0.5
            s.Pitch = 1
            s.Group = "SFX"
            s.RollOffMinDistance = 2
            s.RollOffMaxDistance = 40
            s.AffectedByTimeScale = false
            s.Parent = part
            note("props", s.Volume == 0.5 and s.SoundAsset == "short" and s.Group == "SFX"
                and s.RollOffMinDistance == 2 and s.RollOffMaxDistance == 40 and s.AffectedByTimeScale == false
                and s.Looped == false and s.Autoplay == false)
            note("badvolume", not pcall(function() s.Volume = 11 end))
            note("badtype", not pcall(function() s.Looped = "yes" end))
            note("readonly", not pcall(function() s.Playing = true end))
            note("stopped", s.Playing == false and s.Paused == false and s.TimePosition == 0)
            note("methods", not pcall(function() part:Play() end))

            local result = Instance.new("Part")
            result.Name = "Result"
            result.Parent = game.World
            local ended = 0
            local function publish() result.Name = table.concat(out, ";") .. "|ended=" .. ended end

            s.Ended:Connect(function() ended += 1; publish() end)
            s:Play()
            note("playing", s.Playing and not s.Paused)
            note("length", math.abs(s.TimeLength - 0.25) < 0.001)
            s:Pause()
            note("paused", s.Paused and not s.Playing)
            s:Resume()
            note("resumed", s.Playing)
            s:Stop()
            note("stopped2", not s.Playing and s.TimePosition == 0)
            s.TimePosition = 0.05
            s:Play()
            note("seek", math.abs(s.TimePosition - 0.05) < 0.005)
            publish()
        )", "audio_test.luau");
        check(diagnostic.empty(), "script: " + diagnostic);

        Instance *result = nullptr;
        for (Instance *child : rig.world.children())
            if (child->name().starts_with("alias="))
                result = child;
        check(result != nullptr, "script published its notes");
        std::string notes = result->name();
        for (const std::string &line : {"alias=true", "service=true", "device=true", "group=true", "master=true",
                                        "voices=true", "oneshot=true", "plain=true", "active=true", "unknown=true",
                                        "badkey=true", "badvalue=true", "badtype=true", "preload=true",
                                        "badmaster=true", "stopall=true", "props=true", "badvolume=true",
                                        "readonly=true", "stopped=true", "methods=true", "playing=true", "length=true",
                                        "paused=true", "resumed=true", "stopped2=true", "seek=true", "|ended=0"})
            check(notes.find(line) != std::string::npos, "script check failed: " + line + " in " + notes);
        check(notes.find("=false") == std::string::npos, "a script check was false: " + notes);

        // The sound plays on in game time and Ended reaches the script.
        rig.audio->update(0.1f);
        check(runtime.takeDiagnostics().empty(), "no script diagnostics yet");
        rig.audio->update(0.3f);
        Instance *after = nullptr;
        for (Instance *child : rig.world.children())
            if (child->name().starts_with("alias="))
                after = child;
        check(after != nullptr && after->name().ends_with("|ended=1"), "Ended reached the script: " + after->name());
        check(runtime.takeDiagnostics().empty(), "no script diagnostics");

        // Without a service Sounds still exist as inert instances and the script still runs.
        World bareWorld;
        LuauRuntime bare{bareWorld};
        const std::string bareDiagnostic = bare.execute(R"(
            assert(game.AudioService == nil)
            local s = Instance.new("Sound")
            s.Parent = game.World
            s:Play()
            assert(s.Playing == false)
            assert(s.Ended ~= nil)
        )", "bare.luau");
        check(bareDiagnostic.empty(), "bare runtime: " + bareDiagnostic);

        // A destroyed sound's handle errors cleanly.
        Rig again;
        LuauRuntime second{again.world};
        second.setAudio(*again.audio);
        const std::string destroyed = second.execute(R"(
            local s = Instance.new("Sound")
            s.SoundAsset = "dc"
            s.Parent = game.World
            s:Play()
            local ok = pcall(function() s:Destroy() end)
            assert(ok)
            assert(not pcall(function() return s.Playing end))
            assert(game.AudioService:GetActiveVoices() == 0)
        )", "destroyed.luau");
        check(destroyed.empty(), "destroyed sound: " + destroyed);
    }
}

int main() {
    // Whatever a test asks for, never open the real output device.
    york::engine::platform::setEnvironment("YORK_AUDIO", "null");
    try {
        testDecode();
        testMath();
        testOneShots();
        testOneShotCost();
        testVoiceLimit();
        testSoundInstance();
        testSoundPlacement();
        testAutoplayAndSuspend();
        testTimeScalePitch();
        testStreamingAndRates();
        testFailSoft();
        testReflectionAndScenes();
        testProjectAndPack();
        testReadFailures();
        testLuau();
    } catch (const std::exception &error) {
        std::cerr << "AudioTest: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
