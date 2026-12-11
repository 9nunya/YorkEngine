#ifndef YORK_EDITOR_GAME_BUILDER_HXX
#define YORK_EDITOR_GAME_BUILDER_HXX

#include <filesystem>
#include <optional>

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
    // Other platforms: a single executable with the pack appended to it.
    //
    // The build fails on any Luau or shader error before writing anything,
    // then launches the result once with --check to prove it starts.
    class GameBuilder {
    public:
        GameBuilder(const engine::Project &project, EditorLog &log);

        // Returns the built app (or folder) on success.
        std::optional<std::filesystem::path> build(const std::filesystem::path &outputFolder);

        // york-player beside the editor; empty if missing.
        [[nodiscard]] static std::filesystem::path findRuntime();
        [[nodiscard]] static std::filesystem::path findShaders();

    private:
        bool compileScripts();
        bool buildPack(engine::pack::GamePack &pack);
        bool bundleLibraries(const std::filesystem::path &binary, const std::filesystem::path &frameworks);
        bool bundleVulkan(const std::filesystem::path &frameworks, const std::filesystem::path &resources);
        void writeInfoPlist(const std::filesystem::path &contents, const std::string &executable);
        bool fail(const std::string &message);

        const engine::Project &project_;
        EditorLog &log_;
    };
}

#endif // YORK_EDITOR_GAME_BUILDER_HXX
