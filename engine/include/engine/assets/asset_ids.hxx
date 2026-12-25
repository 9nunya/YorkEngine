#ifndef YORK_ENGINE_ASSETS_ASSET_IDS_HXX
#define YORK_ENGINE_ASSETS_ASSET_IDS_HXX

#include <functional>
#include <set>
#include <string>
#include <string_view>

namespace york::engine {
    struct Project;
    using AssetIds = std::set<std::string, std::less<>>;

    // Every asset ID written out in `text`.
    void collectAssetIds(std::string_view text, AssetIds &out);
    // Every asset ID a project's scenes and scripts write out: what is loaded
    // ahead when it starts. A game that builds an ID from parts keeps that
    // asset out, to load it when it is wanted.
    [[nodiscard]] AssetIds projectAssetIds(const Project &project);
}

#endif // YORK_ENGINE_ASSETS_ASSET_IDS_HXX
