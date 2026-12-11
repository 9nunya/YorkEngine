#include "engine/audio/audio_decode.hxx"

#include <algorithm>
#include <stdexcept>
#include <utility>

#include "miniaudio.h"

namespace york::engine::audio {
    namespace {
        // Closes the decoder on every path out of a function.
        struct Decoder {
            ma_decoder decoder{};
            bool open{};

            Decoder(const std::string_view encoded) {
                const ma_decoder_config config = ma_decoder_config_init(ma_format_f32, 0, 0);
                if (ma_decoder_init_memory(encoded.data(), encoded.size(), &config, &decoder) != MA_SUCCESS)
                    throw std::runtime_error("not a supported audio file (wav, flac, mp3 and ogg are)");
                open = true;
                if (decoder.outputChannels == 0 || decoder.outputSampleRate == 0) {
                    ma_decoder_uninit(&decoder);
                    open = false;
                    throw std::runtime_error("audio file has no channels or no sample rate");
                }
            }

            ~Decoder() {
                if (open)
                    ma_decoder_uninit(&decoder);
            }

            Decoder(const Decoder &) = delete;
            Decoder &operator=(const Decoder &) = delete;

            [[nodiscard]] std::uint64_t length() {
                ma_uint64 frames = 0;
                return ma_decoder_get_length_in_pcm_frames(&decoder, &frames) == MA_SUCCESS ? frames : 0;
            }
        };
    }

    AudioInfo probe(const std::string_view encoded) {
        Decoder decoder{encoded};
        return {decoder.decoder.outputChannels, decoder.decoder.outputSampleRate, decoder.length()};
    }

    std::shared_ptr<AudioClip> decode(std::string encoded, const float streamAfterSeconds) {
        auto clip = std::make_shared<AudioClip>();
        {
            Decoder decoder{encoded};
            clip->channels = decoder.decoder.outputChannels;
            clip->sampleRate = decoder.decoder.outputSampleRate;
            clip->frames = decoder.length();
            const auto limit = static_cast<std::uint64_t>(
                std::max(streamAfterSeconds, 0.0f) * static_cast<float>(clip->sampleRate));
            if (clip->frames > limit) {
                clip->streamed = true;
            } else {
                // The length is unknown for some formats (vorbis), so read until
                // the end or the limit and trust what was actually produced.
                constexpr std::uint64_t chunkFrames = 4096;
                std::vector<float> pcm;
                std::uint64_t total = 0;
                while (true) {
                    pcm.resize(static_cast<std::size_t>((total + chunkFrames) * clip->channels));
                    ma_uint64 read = 0;
                    const ma_result result = ma_decoder_read_pcm_frames(
                        &decoder.decoder, pcm.data() + total * clip->channels, chunkFrames, &read);
                    total += read;
                    if (total > limit) {
                        clip->streamed = true;
                        break;
                    }
                    if (result != MA_SUCCESS || read < chunkFrames)
                        break;
                }
                if (!clip->streamed) {
                    pcm.resize(static_cast<std::size_t>(total * clip->channels));
                    clip->frames = total;
                    clip->pcm = std::move(pcm);
                }
            }
        }
        if (clip->streamed)
            clip->encoded = std::move(encoded);
        return clip;
    }
}
