#include "engine/audio/audio_assets.hxx"

#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>

namespace york::engine::audio {
    AudioService::AssetProvider packProvider(std::shared_ptr<const pack::GamePack> pack) {
        return [pack = std::move(pack)](std::string_view assetId) -> std::optional<std::string> {
            if (const std::string *data = pack->find(std::string{pack::kAudioPrefix} + std::string{assetId}))
                return *data;
            return std::nullopt;
        };
    }

    AudioService::AssetProvider fileProvider(
        std::function<std::optional<std::filesystem::path>(std::string_view assetId)> locator) {
        return [locator = std::move(locator)](std::string_view assetId) -> std::optional<std::string> {
            if (!locator)
                return std::nullopt;
            const auto source = locator(assetId);
            if (!source)
                return std::nullopt;
            std::ifstream file{*source, std::ios::binary};
            if (!file)
                throw std::runtime_error("cannot read " + source->generic_string());
            return std::string{std::istreambuf_iterator<char>{file}, {}};
        };
    }
}
