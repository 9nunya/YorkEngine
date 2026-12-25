#ifndef YORK_EDITOR_GAME_BUILDER_HXX
#define YORK_EDITOR_GAME_BUILDER_HXX

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "editor/editor_log.hxx"
#include "engine/pack/game_pack.hxx"
#include "engine/project/project.hxx"

namespace york::editor {
    // Turns a project into a native, standalone game (F5). Always Release:
    // the packaged runtime is the Release york-player built with the editor.
    //
    // All content is compiled and packed into one obfuscated container: Luau
    // to bytecode, GLSL to SPIR-V, models to cooked binary bundles, plus the
    // scenes. No source, project manifest or raw shader ships.
    //
    // macOS: <output>/<Name>.app, self-contained. The Release player, the
    // pack (Contents/Resources/game.ypak, kept out of the signed binary),
    // every non-system dylib relinked into the bundle, the Vulkan loader and
    // MoltenVK with an ICD manifest, Info.plist, and an ad-hoc signature.
    // Other platforms: a single executable with the pack appended to it; on
    // Windows a large pack lies beside it instead, as <Name>.ypak.
    //
    // The build fails on any Luau or shader error before writing anything,
    // then launches the result once with --check to prove it starts.
    class GameBuilder {
    public:
        GameBuilder(const engine::Project &project, EditorLog &log);

        // Returns the built app (or folder) on success.
        std::optional<std::filesystem::path> build(const std::filesystem::path &outputFolder);

        // The same for any of platforms(), from any of them; content is
        // compiled once. Several targets each get a folder of their own. Other
        // platforms' players are downloaded on first use (playerDirectory).
        // Built on Windows, a macOS or Linux game is a .tar. Only a game for
        // this machine is launched to check it. Empty on failure.
        std::vector<std::filesystem::path> buildFor(const std::vector<std::string> &targets,
                                                    const std::filesystem::path &outputFolder);
        [[nodiscard]] static const std::vector<std::string> &platforms();
        [[nodiscard]] static std::string hostPlatform();

        // york-player beside the editor; empty if missing.
        [[nodiscard]] static std::filesystem::path findRuntime();
        [[nodiscard]] static std::filesystem::path findShaders();

    private:
        bool compileScripts();
        bool buildPack(engine::pack::GamePack &pack);
        bool bundleLibraries(const std::filesystem::path &binary, const std::filesystem::path &frameworks);
        bool bundleVulkan(const std::filesystem::path &frameworks, const std::filesystem::path &resources);
        [[nodiscard]] std::string infoPlist(const std::string &executable) const;
        std::optional<std::filesystem::path> buildHost(const engine::pack::GamePack &pack,
                                                       const std::filesystem::path &outputFolder);
        std::optional<std::filesystem::path> assemble(const engine::pack::GamePack &pack, const std::string &platform,
                                                      const std::filesystem::path &player,
                                                      const std::filesystem::path &outputFolder);
        bool starts(const std::filesystem::path &binary);
        void addWindowsData(const engine::pack::GamePack &pack, const std::filesystem::path &product, std::uint64_t seed);
        bool fail(const std::string &message);

        const engine::Project &project_;
        EditorLog &log_;
    };
}

#endif // YORK_EDITOR_GAME_BUILDER_HXX
