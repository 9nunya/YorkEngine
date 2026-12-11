#ifndef YORK_ENGINE_AUDIO_DECODE_HXX
#define YORK_ENGINE_AUDIO_DECODE_HXX

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace york::engine::audio {
    // What an encoded file is, read from its header.
    struct AudioInfo {
        unsigned channels{};
        unsigned sampleRate{};
        // Length in frames; 0 when the format cannot tell without decoding
        // (ogg vorbis).
        std::uint64_t frames{};
    };

    // An audio file ready to play. A short file is decoded once to
    // interleaved float PCM and shared by every voice that plays it. A long
    // one (music) keeps its encoded bytes and each voice decodes its own
    // stream from them.
    struct AudioClip {
        unsigned channels{};
        unsigned sampleRate{};
        std::uint64_t frames{};
        bool streamed{};
        // Interleaved float frames; empty when streamed.
        std::vector<float> pcm;
        // The file as read; only kept when streamed.
        std::string encoded;

        [[nodiscard]] double durationSeconds() const noexcept {
            return sampleRate != 0 ? static_cast<double>(frames) / sampleRate : 0.0;
        }
    };

    // wav, flac, mp3 and ogg vorbis. Both throw std::runtime_error when the
    // bytes are not a supported, decodable audio file.
    [[nodiscard]] AudioInfo probe(std::string_view encoded);
    // Files longer than `streamAfterSeconds` are streamed instead of decoded.
    [[nodiscard]] std::shared_ptr<AudioClip> decode(std::string encoded, float streamAfterSeconds);
}

#endif // YORK_ENGINE_AUDIO_DECODE_HXX
