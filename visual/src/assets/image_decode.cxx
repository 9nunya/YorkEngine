#define STB_IMAGE_IMPLEMENTATION

#include <stb_image.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

#include "assets/image_decode.hxx"

namespace york::assets {
    types::ImageData decodeImage(
        std::string name,
        std::string mimeType,
        const std::vector<uint8_t> &encodedBytes) {
        if (encodedBytes.empty() || encodedBytes.size() > std::numeric_limits<int>::max())
            throw std::runtime_error("imported image is empty or exceeds the decoder limit");

        int width = 0;
        int height = 0;
        int sourceChannels = 0;
        stbi_uc *decoded = stbi_load_from_memory(
            encodedBytes.data(), static_cast<int>(encodedBytes.size()),
            &width, &height, &sourceChannels, STBI_rgb_alpha);
        if (decoded == nullptr)
            throw std::runtime_error("failed to decode imported image: " +
                std::string(stbi_failure_reason() == nullptr ? "unknown decoder error" : stbi_failure_reason()));
        const std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> decodedPixels{decoded, stbi_image_free};
        (void)sourceChannels;

        if (width <= 0 || height <= 0)
            throw std::runtime_error("decoded imported image has invalid dimensions");
        const uint64_t pixelCount = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
        if (pixelCount > std::numeric_limits<size_t>::max() / 4)
            throw std::length_error("decoded imported image is too large");
        const size_t rgbaByteCount = static_cast<size_t>(pixelCount * 4);

        types::ImageData imageData{
            .name = std::move(name),
            .mimeType = std::move(mimeType),
            .width = static_cast<uint32_t>(width),
            .height = static_cast<uint32_t>(height),
        };
        imageData.rgbaPixels.assign(decodedPixels.get(), decodedPixels.get() + rgbaByteCount);
        return imageData;
    }

    void decodeImages(std::vector<types::ImageData> &images, const ImageStorage storage,
                      const std::function<void(float)> &progress) {
        std::vector<types::ImageData *> waiting;
        for (types::ImageData &image : images)
            if (!image.encoded.empty())
                waiting.push_back(&image);
        if (waiting.empty())
            return;
        std::atomic<size_t> next{0}, done{0};
        std::mutex failureMutex;
        std::exception_ptr failure;
        const auto work = [&] {
            try {
                for (size_t i = next++; i < waiting.size(); i = next++) {
                    types::ImageData &image = *waiting[i];
                    types::ImageData decoded = decodeImage({}, {}, image.encoded);
                    image.width = decoded.width;
                    image.height = decoded.height;
                    if (storage == ImageStorage::Pixels) {
                        image.rgbaPixels = std::move(decoded.rgbaPixels);
                        image.encoded = {};
                    }
                    const size_t finished = ++done;
                    if (progress)
                        progress(static_cast<float>(finished) / static_cast<float>(waiting.size()));
                }
            } catch (...) {
                next = waiting.size();   // the others need not go on
                const std::scoped_lock lock{failureMutex};
                if (!failure)
                    failure = std::current_exception();
            }
        };
        const size_t helpers = std::min<size_t>(
            {waiting.size() - 1, 3, std::max(1u, std::thread::hardware_concurrency() / 3)});
        std::vector<std::thread> threads;
        threads.reserve(helpers);
        try {
            for (size_t i = 0; i < helpers; ++i)
                threads.emplace_back(work);
        } catch (...) {
            // No thread to be had, or no memory for one: the ones there are do the
            // rest. Nothing may leave here before they are joined.
        }
        work();
        for (std::thread &thread : threads)
            thread.join();
        if (failure)
            std::rethrow_exception(failure);
    }
}
