#ifndef YORK_ENGINE_PROJECT_ASSET_DATABASE_HXX
#define YORK_ENGINE_PROJECT_ASSET_DATABASE_HXX

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "engine/project/project.hxx"

namespace york::engine {
    struct AssetRecord {
        std::string id;
        std::filesystem::path source;
        std::string type;
        std::string contentHash;
    };

    // Sidecars are authored data; records and hashes are rebuilt on each scan.
    // Scanning rejects broken sidecars, duplicate IDs and unsafe source paths.
    class AssetDatabase {
    public:
        explicit AssetDatabase(Project project);
        [[nodiscard]] std::vector<AssetRecord> scan() const;
        // Assigns a new ID to a source that does not already have a sidecar.
        [[nodiscard]] AssetRecord registerSource(const std::filesystem::path &source) const;
        [[nodiscard]] std::optional<AssetRecord> find(std::string_view id) const;
        // Validates the source through the existing importer; returns CPU data
        // only and does not allocate GPU resources or persist cooked output.
        void inspect(const AssetRecord &asset) const;
    private:
        Project project_;
    };
}

#endif
