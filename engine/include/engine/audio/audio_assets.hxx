#ifndef YORK_ENGINE_AUDIO_ASSETS_HXX
#define YORK_ENGINE_AUDIO_ASSETS_HXX

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>

#include "engine/audio/audio_service.hxx"
#include "engine/pack/game_pack.hxx"

namespace york::engine::audio {
    // A packed game: audio bytes are the "audio/<asset id>" pack entries.
    [[nodiscard]] AudioService::AssetProvider packProvider(std::shared_ptr<const pack::GamePack> pack);

    // A loose project: the asset database's locator names the source file,
    // which is read whole. Throws std::runtime_error for an unreadable file
    // (the AudioService reports that once and moves on).
    [[nodiscard]] AudioService::AssetProvider fileProvider(
        std::function<std::optional<std::filesystem::path>(std::string_view assetId)> locator);
}

#endif // YORK_ENGINE_AUDIO_ASSETS_HXX
