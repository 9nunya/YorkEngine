#ifndef YORK_ENGINE_GAME_PACK_HXX
#define YORK_ENGINE_GAME_PACK_HXX

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace york::engine::pack {
    // A built game's content (F5): Luau bytecode, compiled SPIR-V, cooked
    // meshes and scenes, in one container. Nothing in it is source; every
    // byte is masked with a keystream seeded per pack, so the file reveals no
    // text, names or structure to a casual reader.
    //
    // Layout: "YPAK" u32 version u64 seed u64 indexSize, masked index
    // (u32 count, then per entry u32 nameSize name u64 offset u64 size, offsets
    // from the end of the index), then the entries, each masked on its own so
    // one can be read without the others, then the footer u64 packStart
    // "YPAKEND!" so a pack appended to an executable can be found from the end
    // of the file.
    inline constexpr std::uint32_t kPackVersion = 2;

    // Well-known entries.
    inline constexpr std::string_view kMetaEntry = "meta";
    // What the scripts and scenes name, to be loaded ahead: one asset id a line.
    inline constexpr std::string_view kPrefetchEntry = "prefetch";
    // What an asset is called: "<asset id>\t<file name without its extension>" a line.
    inline constexpr std::string_view kNamesEntry = "names";
    inline constexpr std::string_view kLuauPrefix = "luau/";
    inline constexpr std::string_view kScenePrefix = "scene/";
    inline constexpr std::string_view kMeshPrefix = "mesh/";
    inline constexpr std::string_view kShaderPrefix = "shader/";
    inline constexpr std::string_view kAudioPrefix = "audio/";
    inline constexpr std::string_view kImagePrefix = "image/";
    inline constexpr std::string_view kFontPrefix = "font/";
    inline constexpr std::string_view kMotionPrefix = "motion/";

    // Entries put in are held in memory; those of a pack opened from a file stay
    // in it until read. Every const member is safe from any number of threads.
    class GamePack {
    public:
        void put(std::string name, std::string data);
        [[nodiscard]] bool contains(std::string_view name) const { return entries_.contains(name); }
        // Bytes of one entry, without reading it; 0 when there is none.
        [[nodiscard]] std::uint64_t size(std::string_view name) const;
        // nullopt if there is no such entry; throws if the file cannot be read.
        [[nodiscard]] std::optional<std::string> read(std::string_view name) const;
        // Reads an entry through and drops it, so the system has it at hand for a
        // later read(). Gives up between small pieces once `stop` is set.
        void warm(std::string_view name, const std::atomic<bool> &stop) const;
        [[nodiscard]] std::vector<std::string> names() const;

        // The complete pack (header, masked index and entries).
        [[nodiscard]] std::string encode(std::uint64_t seed) const;
        [[nodiscard]] std::uint64_t encodedSize() const;
        // What appendTo adds to a file: the pack and its footer.
        [[nodiscard]] std::uint64_t tailSize() const { return encodedSize() + 16; }
        // The same in memory, for a file of `start` bytes.
        [[nodiscard]] std::string encodeTail(std::uint64_t start, std::uint64_t seed) const;
        // Appends the encoded pack to an existing file (an executable).
        void appendTo(const std::filesystem::path &file, std::uint64_t seed) const;
        // Not onto the file this pack is itself read from: that throws.
        void writeTo(const std::filesystem::path &file, std::uint64_t seed) const;

        // A pack stored in `file` on its own, or appended to its end. Reads
        // only its index, so the file must stay where it is. nullopt if the
        // file has none; throws on a damaged pack.
        [[nodiscard]] static std::optional<GamePack> readFrom(const std::filesystem::path &file);
        // A pack held in memory exactly as encode() wrote it. Throws on a
        // damaged or foreign pack.
        [[nodiscard]] static GamePack decode(std::string_view data);

    private:
        struct Entry {
            std::string data;          // in memory
            std::uint64_t offset{};    // or in file_, from its start
            std::uint64_t size{};
            std::uint64_t seed{};
            bool inFile{false};
        };
        void write(std::ostream &out, std::uint64_t seed) const;
        [[nodiscard]] std::string load(const Entry &entry) const;

        std::map<std::string, Entry, std::less<>> entries_;
        std::filesystem::path file_;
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
