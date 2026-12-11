#ifndef YORK_ENGINE_PROJECT_ASSET_DATABASE_HXX
#define YORK_ENGINE_PROJECT_ASSET_DATABASE_HXX

#include <filesystem>
#include <memory>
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
        // The project-relative source file of an asset ID, without hashing
        // anything. Backed by an index of the sidecars that is built once and
        // rebuilt only when an ID is missing or its file has gone, so the
        // lookups a scene load makes (one per mesh, clip, skin) stay cheap
        // however large the asset roots are. nullopt if no sidecar has the ID.
        [[nodiscard]] std::optional<std::filesystem::path> locate(std::string_view id) const;
        // Validates the source through the existing importer; returns CPU data
        // only and does not allocate GPU resources or persist cooked output.
        void inspect(const AssetRecord &asset) const;
    private:
        struct Index;
        Project project_;
        // Shared, so copies of the database keep one index.
        std::shared_ptr<Index> index_;
    };
}

#endif
