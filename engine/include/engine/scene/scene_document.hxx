#ifndef YORK_ENGINE_SCENE_DOCUMENT_HXX
#define YORK_ENGINE_SCENE_DOCUMENT_HXX

#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "engine/reflection/reflection.hxx"

namespace york::engine {
    class Instance;
    class World;
}

namespace york::engine::scene {
    // `.yorkscene`, schema version 1: a JSON description of the authored part
    // of the World (F3). Explicit, versioned properties from the reflection
    // registry only; never raw memory, GPU handles, connections or solver
    // state. Cross references (constraint attachments, cameras) use ids that
    // are local to one document.
    //
    //   {"format": "york.scene", "schemaVersion": 1,
    //    "world": {"properties": {...}},
    //    "instances": [{"class": "Part", "id": 1, "properties": {...}, "children": [...]}]}
    inline constexpr unsigned kSchemaVersion = 1;
    inline constexpr std::string_view kExtension = ".yorkscene";

    // Engine-lifetime objects (observer, default camera) are not part of any
    // scene; a save skips them and a Replace load leaves them alone.
    using KeepPredicate = std::function<bool(const Instance &)>;

    [[nodiscard]] std::string serialize(const World &world, const reflection::PropertyContext &context,
                                        const KeepPredicate &isEngineOwned);

    // The same document for an arbitrary set of subtrees (editor undo,
    // duplicate, copy/paste). References that leave the set are saved as
    // null. World properties are not included.
    [[nodiscard]] std::string serializeInstances(std::span<const Instance *const> roots,
                                                 const reflection::PropertyContext &context);

    // A fully built scene that has not touched the World yet.
    struct ParsedScene {
        std::vector<std::unique_ptr<Instance>> roots;
        std::vector<std::pair<const reflection::PropertyInfo *, reflection::PropertyValue>> worldProperties;
        // Unknown properties and dangling references: loaded anyway, reported.
        std::vector<std::string> warnings;
    };

    // Parses, validates, constructs and resolves references. Throws
    // std::runtime_error (with the JSON path) for anything malformed.
    [[nodiscard]] ParsedScene parse(std::string_view json, const reflection::PropertyContext &context);

    // Replace load: destroys the current authored content, then attaches the
    // parsed roots in order and applies World properties. Engine-owned
    // children are kept. `parse` already did everything that can fail on
    // bad input, so this only fails if an Instance setter rejects a value.
    void replaceWorldContent(World &world, ParsedScene scene, const reflection::PropertyContext &context,
                             const KeepPredicate &isEngineOwned);

    [[nodiscard]] std::string readFile(const std::filesystem::path &path);
    // Writes beside the target and renames over it, so a failed save never
    // truncates the previous file.
    void writeFileAtomically(const std::filesystem::path &path, std::string_view content);
}

#endif // YORK_ENGINE_SCENE_DOCUMENT_HXX
