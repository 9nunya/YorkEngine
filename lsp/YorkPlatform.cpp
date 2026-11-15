#include "YorkPlatform.hpp"

#include <filesystem>
#include <memory>
#include <system_error>

#include "LSP/WorkspaceFileResolver.hpp"
#include "Platform/LSPPlatform.hpp"

namespace {
    namespace fs = std::filesystem;

    bool contains(const fs::path& root, const fs::path& path) {
        auto part = path.begin();
        for (auto component = root.begin(); component != root.end(); ++component, ++part)
            if (part == path.end() || *part != *component) return false;
        return true;
    }

    class YorkPlatform final : public LSPPlatform {
    public:
        using LSPPlatform::LSPPlatform;

        std::optional<Luau::ModuleInfo> resolveStringRequire(
            const Luau::ModuleInfo* context, const std::string& request, const Luau::TypeCheckLimits&) override {
            if (!context || request.empty()) return std::nullopt;
            fs::path relative{request};
            if (relative.is_absolute() || relative.has_root_name() || relative.has_root_directory()) return std::nullopt;
            for (const auto& component : relative)
                if (component == "..") return std::nullopt;
            if (relative.extension() != ".luau") relative += ".luau";

            const auto source = resolveToRealPath(context->name);
            if (!source || source->scheme != "file") return std::nullopt;
            fs::path directory = fs::path{source->fsPath()}.parent_path();
            std::error_code error;
            // The closest directory containing a .yorkproj identifies the
            // project even when the client opens a larger workspace.
            while (!directory.empty()) {
                if (fs::is_directory(directory, error)) {
                    for (fs::directory_iterator it{directory, error}, end; !error && it != end; it.increment(error)) {
                        if (it->path().extension() != ".yorkproj" || !it->is_regular_file(error)) continue;
                        const fs::path root = fs::weakly_canonical(directory / "src", error);
                        if (error || !fs::is_directory(root, error) || error) return std::nullopt;
                        const fs::path candidate = fs::weakly_canonical(root / relative, error);
                        if (error || !contains(root, candidate) || !fs::is_regular_file(candidate, error) || error)
                            return std::nullopt;
                        return Luau::ModuleInfo{fileResolver->getModuleName(Uri::file(candidate.string()))};
                    }
                }
                if (error) return std::nullopt;
                const fs::path parent = directory.parent_path();
                if (parent == directory) break;
                directory = parent;
            }
            return std::nullopt;
        }

        // Upstream suggestions and auto-import edits use file-relative paths,
        // which do not describe York's require semantics.
        std::unique_ptr<Luau::RequireSuggester> getRequireSuggester() override { return nullptr; }
        void handleSuggestImports(const TextDocument&, const Luau::SourceModule&, const ClientConfiguration&,
            size_t, bool, std::vector<lsp::CompletionItem>&) override {}
        void handleUnknownSymbolFix(const UnknownSymbolFixContext&, const Luau::UnknownSymbol&,
            const std::optional<lsp::Diagnostic>&, std::vector<lsp::CodeAction>&) override {}
        std::vector<lsp::TextEdit> computeAddAllMissingImportsEdits(
            const UnknownSymbolFixContext&, const std::vector<Luau::TypeError>&) override { return {}; }
    };
}

std::unique_ptr<LSPPlatform> makeYorkPlatform(WorkspaceFileResolver* resolver, WorkspaceFolder* workspace) {
    return std::make_unique<YorkPlatform>(resolver, workspace);
}
