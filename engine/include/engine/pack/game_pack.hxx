#ifndef YORK_ENGINE_GAME_PACK_HXX
#define YORK_ENGINE_GAME_PACK_HXX

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace york::engine::pack {
    // A built game's content (F5): Luau bytecode, compiled SPIR-V, cooked
    // meshes and scenes, in one container. Nothing in it is source; every
    // byte of the body is masked with a keystream seeded per pack, so the
    // file reveals no text, names or structure to a casual reader.
    //
    // Layout: "YPAK" u32 version u64 seed u64 bodySize, masked body
    // (u32 count, then per entry u32 nameSize name u64 dataSize data),
    // then the footer u64 packStart "YPAKEND!" so a pack appended to an
    // executable can be found from the end of the file.
    inline constexpr std::uint32_t kPackVersion = 1;

    // Well-known entries.
    inline constexpr std::string_view kMetaEntry = "meta";
    inline constexpr std::string_view kLuauPrefix = "luau/";
    inline constexpr std::string_view kScenePrefix = "scene/";
    inline constexpr std::string_view kMeshPrefix = "mesh/";
    inline constexpr std::string_view kShaderPrefix = "shader/";
    inline constexpr std::string_view kAudioPrefix = "audio/";
    inline constexpr std::string_view kImagePrefix = "image/";
    inline constexpr std::string_view kFontPrefix = "font/";
    inline constexpr std::string_view kMotionPrefix = "motion/";

    class GamePack {
    public:
        void put(std::string name, std::string data);
        [[nodiscard]] const std::string *find(std::string_view name) const;
        [[nodiscard]] const std::map<std::string, std::string, std::less<>> &entries() const noexcept { return entries_; }

        // The complete pack (header, masked body, footer).
        [[nodiscard]] std::string encode(std::uint64_t seed) const;
        // Appends the encoded pack to an existing file (an executable).
        void appendTo(const std::filesystem::path &file, std::uint64_t seed) const;
        // What appendTo adds to a file of `start` bytes.
        [[nodiscard]] std::string encodeTail(std::uint64_t start, std::uint64_t seed) const;
        void writeTo(const std::filesystem::path &file, std::uint64_t seed) const;

        // A pack stored in `file` on its own, or appended to its end.
        // nullopt if the file has none; throws on a damaged pack.
        [[nodiscard]] static std::optional<GamePack> readFrom(const std::filesystem::path &file);
        // A pack held in memory exactly as encode() wrote it. Throws on a
        // damaged or foreign pack.
        [[nodiscard]] static GamePack decode(std::string_view data);

    private:
        std::map<std::string, std::string, std::less<>> entries_;
    };

    // "meta": what the player needs instead of a project manifest.
    struct GameMeta {
        std::string name;
        // Module name of the entry script ("main.luau").
        std::string entryModule;
        // Pack entry of the startup scene, empty when the game has none.
        std::string startupScene;
        bool strictNet{true};
    };

    [[nodiscard]] std::string encodeMeta(const GameMeta &meta);
    [[nodiscard]] GameMeta decodeMeta(std::string_view data);
}

#endif // YORK_ENGINE_GAME_PACK_HXX
