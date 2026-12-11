#ifndef YORK_EDITOR_LUAU_LANGUAGE_SERVICE_HXX
#define YORK_EDITOR_LUAU_LANGUAGE_SERVICE_HXX

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "engine/project/asset_database.hxx"

namespace york::editor {
    // Zero-based line and byte column, like Luau's own Position.
    struct SourcePosition {
        int line{};
        int column{};
    };

    struct ScriptDiagnostic {
        SourcePosition start;
        SourcePosition end;
        bool error{true};
        std::string message;
    };

    struct ScriptCompletion {
        std::string label;
        // The completion's type, e.g. "(value: number) -> number".
        std::string detail;
        bool isFunction{};
    };

    struct ScriptLocation {
        std::filesystem::path path;
        SourcePosition position;
    };

    // In-process Luau language service (E3 "LSP" without a server process):
    // type checking, autocomplete, hover and go-to-definition straight from
    // Luau.Analysis. It is the same Luau the engine VM runs, it loads the
    // York definitions (YorkEngine.d.luau) and resolves require() exactly like
    // the runtime: "name" is src/name.luau and may not leave src/.
    //
    // The standalone york-lsp (lsp/) stays for external editors; the editor
    // does not need it.
    class LuauLanguageService {
    public:
        // `definitions` is the YorkEngine.d.luau source.
        LuauLanguageService(std::filesystem::path projectRoot, std::string_view definitions);
        ~LuauLanguageService();

        LuauLanguageService(const LuauLanguageService &) = delete;
        LuauLanguageService &operator=(const LuauLanguageService &) = delete;

        // YorkEngine.d.luau from $YORK_LUAU_DEFINITIONS, beside the editor
        // executable, or the development checkout, in that order.
        [[nodiscard]] static std::optional<std::string> loadDefinitions();

        [[nodiscard]] bool definitionsLoaded() const noexcept;
        [[nodiscard]] const std::string &definitionsError() const noexcept { return definitionsError_; }

        // Open editor buffers take precedence over disk, so analysis follows
        // what the user sees, saved or not.
        void setDocument(const std::filesystem::path &path, std::string text);
        void closeDocument(const std::filesystem::path &path);
        // A file changed on disk (save, external edit, rename).
        void fileChanged(const std::filesystem::path &path);

        // Each call checks lazily; only dirty modules are re-checked.
        [[nodiscard]] std::vector<ScriptDiagnostic> diagnostics(const std::filesystem::path &path);
        [[nodiscard]] std::vector<ScriptCompletion> complete(const std::filesystem::path &path, SourcePosition at);
        // Project asset IDs for supported asset string arguments or properties.
        // The provider is queried on demand so imports and removals are reflected.
        void setAssetProvider(std::function<std::vector<engine::AssetRecord>()> provider);
        [[nodiscard]] std::vector<ScriptCompletion> completeAsset(const std::filesystem::path &path, SourcePosition at);
        // Type (and name) of what is under the cursor; empty if nothing.
        [[nodiscard]] std::string hover(const std::filesystem::path &path, SourcePosition at);
        [[nodiscard]] std::optional<ScriptLocation> definition(const std::filesystem::path &path, SourcePosition at);

    private:
        class Impl;
        std::unique_ptr<Impl> impl_;
        std::string definitionsError_;
    };
}

#endif // YORK_EDITOR_LUAU_LANGUAGE_SERVICE_HXX
