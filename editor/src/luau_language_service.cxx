#include "editor/luau_language_service.hxx"
#include "editor/runtime_bundle.hxx"
#include "engine/testing/test_runner.hxx"
#include "editor/executable_path.hxx"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <regex>
#include <system_error>

#include "Luau/Ast.h"
#include "Luau/AstQuery.h"
#include "Luau/Autocomplete.h"
#include "Luau/BuiltinDefinitions.h"
#include "Luau/ConfigResolver.h"
#include "Luau/Error.h"
#include "Luau/FileResolver.h"
#include "Luau/Scope.h"
#include "Luau/Frontend.h"
#include "Luau/ToString.h"
#include "Luau/Type.h"


namespace york::editor {
    namespace fs = std::filesystem;

    namespace {
        [[nodiscard]] std::string moduleName(const fs::path &path) {
            std::error_code error;
            return fs::weakly_canonical(path, error).generic_string();
        }

        [[nodiscard]] bool contains(const fs::path &root, const fs::path &path) {
            auto part = path.begin();
            for (auto component = root.begin(); component != root.end(); ++component, ++part)
                if (part == path.end() || *part != *component)
                    return false;
            return true;
        }

        [[nodiscard]] std::optional<std::string> readText(const fs::path &path) {
            std::ifstream file{path, std::ios::binary};
            if (!file)
                return std::nullopt;
            return std::string{std::istreambuf_iterator<char>{file}, {}};
        }

        // The AstLocal declared at `position` (local, local function, for
        // variable or parameter), if the cursor is on a declaration.
        [[nodiscard]] Luau::AstLocal *declarationAt(const std::vector<Luau::AstNode *> &ancestry,
                                                    const Luau::Position position) {
            const auto pick = [&](const Luau::AstArray<Luau::AstLocal *> &locals) -> Luau::AstLocal * {
                for (Luau::AstLocal *local : locals)
                    if (local->location.containsClosed(position))
                        return local;
                return nullptr;
            };
            for (auto it = ancestry.rbegin(); it != ancestry.rend(); ++it) {
                if (const auto *statement = (*it)->as<Luau::AstStatLocal>())
                    return pick(statement->vars);
                if (const auto *function = (*it)->as<Luau::AstStatLocalFunction>())
                    return function->name->location.containsClosed(position) ? function->name : nullptr;
                if (const auto *loop = (*it)->as<Luau::AstStatFor>())
                    if (loop->var->location.containsClosed(position))
                        return loop->var;
                if (const auto *loop = (*it)->as<Luau::AstStatForIn>())
                    if (Luau::AstLocal *local = pick(loop->vars))
                        return local;
                if (const auto *function = (*it)->as<Luau::AstExprFunction>())
                    if (Luau::AstLocal *local = pick(function->args))
                        return local;
            }
            return nullptr;
        }

        [[nodiscard]] Luau::Position toLuau(const SourcePosition at) {
            return {static_cast<unsigned>(std::max(0, at.line)), static_cast<unsigned>(std::max(0, at.column))};
        }

        [[nodiscard]] SourcePosition fromLuau(const Luau::Position at) {
            return {static_cast<int>(at.line), static_cast<int>(at.column)};
        }

        // Disk plus open buffers, and York's require() rules (mirrors the
        // runtime's resolveModule and lsp/YorkPlatform.cpp).
        // require("york/test") is built into the runtime, not a project file;
        // checking it against the same source the runtime embeds keeps test
        // files free of "unknown require" and gives T.* completion.
        constexpr std::string_view kTestModuleName = "@york/test";

        class ProjectFileResolver final : public Luau::FileResolver {
        public:
            explicit ProjectFileResolver(fs::path sourceRoot) : sourceRoot_{std::move(sourceRoot)} {}

            std::optional<Luau::SourceCode> readSource(const Luau::ModuleName &name) override {
                if (name == kTestModuleName)
                    return Luau::SourceCode{std::string{engine::testing::testModuleSource()},
                                            Luau::SourceCode::Module};
                if (const auto open = documents.find(name); open != documents.end())
                    return Luau::SourceCode{open->second, Luau::SourceCode::Module};
                if (auto text = readText(name))
                    return Luau::SourceCode{std::move(*text), Luau::SourceCode::Module};
                return std::nullopt;
            }

            std::optional<Luau::ModuleInfo> resolveModule(const Luau::ModuleInfo *, Luau::AstExpr *expression,
                                                          const Luau::TypeCheckLimits &) override {
                const auto *literal = expression ? expression->as<Luau::AstExprConstantString>() : nullptr;
                if (literal == nullptr || literal->value.size == 0)
                    return std::nullopt;
                if (std::string_view{literal->value.data, literal->value.size} == "york/test")
                    return Luau::ModuleInfo{std::string{kTestModuleName}};
                fs::path relative{std::string{literal->value.data, literal->value.size}};
                if (relative.is_absolute() || relative.has_root_name() || relative.has_root_directory())
                    return std::nullopt;
                for (const auto &component : relative)
                    if (component == "..")
                        return std::nullopt;
                if (relative.extension() != ".luau")
                    relative += ".luau";
                std::error_code error;
                const fs::path candidate = fs::weakly_canonical(sourceRoot_ / relative, error);
                if (error || !contains(sourceRoot_, candidate))
                    return std::nullopt;
                const std::string name = candidate.generic_string();
                if (!documents.contains(name) && !fs::is_regular_file(candidate, error))
                    return std::nullopt;
                return Luau::ModuleInfo{name};
            }

            std::string getHumanReadableModuleName(const Luau::ModuleName &name) const override {
                if (name == kTestModuleName)
                    return "york/test";
                const fs::path path{name};
                std::error_code error;
                const fs::path relative = fs::relative(path, sourceRoot_, error);
                return error || relative.empty() ? name : relative.generic_string();
            }

            std::map<std::string, std::string> documents;

        private:
            fs::path sourceRoot_;
        };
    }

    class LuauLanguageService::Impl {
    public:
        Impl(fs::path projectRoot, const std::string_view definitions, std::string &definitionsError)
            : resolver{[&] {
                  std::error_code error;
                  return fs::weakly_canonical(projectRoot / "src", error);
              }()},
              frontend{Luau::SolverMode::New, &resolver, &config,
                       Luau::FrontendOptions{.retainFullTypeGraphs = true}} {
            config.defaultConfig.mode = Luau::Mode::Strict;
            Luau::unfreeze(frontend.globals.globalTypes);
            Luau::registerBuiltinGlobals(frontend, frontend.globals);
            const auto loaded = frontend.loadDefinitionFile(frontend.globals, frontend.globals.globalScope,
                                                            std::string{definitions}, "@YorkEngine", false);
            Luau::freeze(frontend.globals.globalTypes);
            definitionsLoaded = loaded.success;
            if (!loaded.success) {
                definitionsError = "YorkEngine.d.luau failed to load";
                if (!loaded.parseResult.errors.empty())
                    definitionsError += ": " + loaded.parseResult.errors.front().getMessage();
            }
        }

        // Checks `name` (and anything it requires) if dirty; returns the
        // module, or nullptr when it cannot be read.
        Luau::ModulePtr check(const std::string &name) {
            if (!resolver.readSource(name))
                return nullptr;
            lastCheck = frontend.check(name);
            return frontend.moduleResolver.getModule(name);
        }

        ProjectFileResolver resolver;
        Luau::NullConfigResolver config;
        Luau::Frontend frontend;
        Luau::CheckResult lastCheck;
        bool definitionsLoaded{};
        std::function<std::vector<engine::AssetRecord>()> assetProvider;
    };

    LuauLanguageService::LuauLanguageService(fs::path projectRoot, const std::string_view definitions)
        : impl_{std::make_unique<Impl>(std::move(projectRoot), definitions, definitionsError_)} {}

    LuauLanguageService::~LuauLanguageService() = default;

    std::optional<std::string> LuauLanguageService::loadDefinitions() {
        std::vector<fs::path> candidates;
        if (const char *explicitPath = std::getenv("YORK_LUAU_DEFINITIONS"); explicitPath && *explicitPath)
            candidates.emplace_back(explicitPath);
        if (const fs::path directory = executableDirectory(); !directory.empty())
            candidates.push_back(directory / "YorkEngine.d.luau");
        if (const auto bundle = runtimeBundleDirectory())
            candidates.push_back(*bundle / "YorkEngine.d.luau");
#if defined(YORK_DEV_LUAU_DEFINITIONS)
        candidates.emplace_back(YORK_DEV_LUAU_DEFINITIONS);
#endif
        for (const fs::path &candidate : candidates)
            if (auto text = readText(candidate))
                return text;
        return std::nullopt;
    }

    bool LuauLanguageService::definitionsLoaded() const noexcept {
        return impl_->definitionsLoaded;
    }

    void LuauLanguageService::setDocument(const fs::path &path, std::string text) {
        const std::string name = moduleName(path);
        impl_->resolver.documents[name] = std::move(text);
        impl_->frontend.markDirty(name);
    }

    void LuauLanguageService::closeDocument(const fs::path &path) {
        const std::string name = moduleName(path);
        impl_->resolver.documents.erase(name);
        impl_->frontend.markDirty(name);
    }

    void LuauLanguageService::fileChanged(const fs::path &path) {
        impl_->frontend.markDirty(moduleName(path));
    }

    std::vector<ScriptDiagnostic> LuauLanguageService::diagnostics(const fs::path &path) {
        const std::string name = moduleName(path);
        std::vector<ScriptDiagnostic> diagnostics;
        if (!impl_->check(name))
            return diagnostics;
        for (const Luau::TypeError &error : impl_->lastCheck.errors) {
            // A check also reports errors in required modules; each file
            // shows only its own.
            if (error.moduleName != name)
                continue;
            diagnostics.push_back({
                .start = fromLuau(error.location.begin),
                .end = fromLuau(error.location.end),
                .error = true,
                .message = Luau::toString(error),
            });
        }
        return diagnostics;
    }

    std::vector<ScriptCompletion> LuauLanguageService::complete(const fs::path &path, const SourcePosition at) {
        const std::string name = moduleName(path);
        std::vector<ScriptCompletion> completions;
        if (!impl_->check(name))
            return completions;
        const Luau::AutocompleteResult result = Luau::autocomplete(
            impl_->frontend, name, toLuau(at),
            [](std::string, std::optional<const Luau::ExternType *>, std::optional<std::string>)
                -> std::optional<Luau::AutocompleteEntryMap> { return std::nullopt; });
        for (const auto &[label, entry] : result.entryMap) {
            if (entry.deprecated || label == Luau::kGeneratedAnonymousFunctionEntryName)
                continue;
            ScriptCompletion completion{.label = label};
            if (entry.type) {
                completion.detail = Luau::toString(*entry.type);
                completion.isFunction = Luau::get<Luau::FunctionType>(Luau::follow(*entry.type)) != nullptr;
            }
            completions.push_back(std::move(completion));
        }
        std::sort(completions.begin(), completions.end(),
                  [](const ScriptCompletion &a, const ScriptCompletion &b) { return a.label < b.label; });
        return completions;
    }

    void LuauLanguageService::setAssetProvider(std::function<std::vector<engine::AssetRecord>()> provider) {
        impl_->assetProvider = std::move(provider);
    }

    std::vector<ScriptCompletion> LuauLanguageService::completeAsset(const fs::path &path, const SourcePosition at) {
        if (!impl_->assetProvider || at.line < 0 || at.column < 0) return {};
        const auto source = impl_->resolver.readSource(moduleName(path));
        if (!source) return {};
        const std::string &text = source->source;
        std::size_t start = 0;
        for (int line = 0; line < at.line; ++line) {
            start = text.find('\n', start);
            if (start == std::string::npos) return {};
            ++start;
        }
        const std::size_t end = text.find('\n', start);
        const std::string_view line{text.data() + start,
            std::min<std::size_t>(static_cast<std::size_t>(at.column),
                                  (end == std::string::npos ? text.size() : end) - start)};
        // Find an unfinished single-line quoted string, ignoring comments and
        // escaped quotes. Only known asset sites get asset suggestions.
        char quote = 0;
        std::size_t opening = 0;
        bool escape = false;
        for (std::size_t i = 0; i < line.size(); ++i) {
            const char c = line[i];
            if (quote) {
                if (escape) escape = false;
                else if (c == '\\') escape = true;
                else if (c == quote) quote = 0;
            } else if (c == '-' && i + 1 < line.size() && line[i + 1] == '-') return {};
            else if (c == '\'' || c == '"') { quote = c; opening = i; }
        }
        if (!quote) return {};
        const std::string before{line.substr(0, opening)};
        const std::string prefix{line.substr(opening + 1)};
        static const std::regex mesh{R"(\.MeshAsset\s*=\s*$)"};
        static const std::regex sound{R"(\.SoundAsset\s*=\s*$)"};
        static const std::regex image{R"(\.Image\s*=\s*$)"};
        static const std::regex animation{R"(:LoadAnimation\s*\(\s*$)"};
        const bool isMesh = std::regex_search(before, mesh);
        const bool isSound = std::regex_search(before, sound);
        const bool isImage = std::regex_search(before, image);
        const bool isAnimation = std::regex_search(before, animation);
        if (!isMesh && !isSound && !isImage && !isAnimation) return {};

        std::vector<ScriptCompletion> result;
        for (const auto &asset : impl_->assetProvider()) {
            const bool suitable = (isMesh && (asset.type == "gltf" || asset.type == "obj")) ||
                                  (isAnimation && asset.type == "gltf") ||
                                  (isSound && asset.type == "audio") || (isImage && asset.type == "image");
            if (!suitable) continue;
            if (!prefix.empty() && !asset.id.starts_with(prefix) &&
                !asset.source.filename().string().starts_with(prefix)) continue;
            // The widget replaces only the word after the last punctuation;
            // a filename containing a hyphen cannot be replaced safely.
            if (prefix.find('-') != std::string::npos && !asset.id.starts_with(prefix)) continue;
            result.push_back({.label = asset.id, .detail = asset.source.generic_string() + " (" + asset.type + ")"});
        }
        std::sort(result.begin(), result.end(), [](const auto &a, const auto &b) { return a.detail < b.detail; });
        return result;
    }

    std::string LuauLanguageService::hover(const fs::path &path, const SourcePosition at) {
        const std::string name = moduleName(path);
        const Luau::ModulePtr module = impl_->check(name);
        const Luau::SourceModule *source = impl_->frontend.getSourceModule(name);
        if (!module || source == nullptr)
            return {};
        const Luau::Position position = toLuau(at);
        std::string label;
        if (const Luau::AstExpr *expression = Luau::findExprAtPosition(*source, position)) {
            if (const auto *local = expression->as<Luau::AstExprLocal>())
                label = local->local->name.value;
            else if (const auto *global = expression->as<Luau::AstExprGlobal>())
                label = global->name.value;
            else if (const auto *index = expression->as<Luau::AstExprIndexName>())
                label = index->index.value;
        }
        std::optional<Luau::TypeId> type = Luau::findTypeAtPosition(*module, *source, position);
        if (!type) {
            // On a declaration ("local answer") there is no expression; look
            // the new binding up in the scope that holds it.
            const auto ancestry = Luau::findAstAncestryOfPosition(*source, position);
            if (Luau::AstLocal *local = declarationAt(ancestry, position)) {
                label = local->name.value;
                if (const Luau::ScopePtr scope = Luau::findScopeAtPosition(*module, local->location.end))
                    type = scope->lookup(Luau::Symbol{local});
            }
        }
        if (!type)
            return label;
        const std::string typeText = Luau::toString(*type);
        return label.empty() ? typeText : label + ": " + typeText;
    }

    std::optional<ScriptLocation> LuauLanguageService::definition(const fs::path &path, const SourcePosition at) {
        const std::string name = moduleName(path);
        const Luau::ModulePtr module = impl_->check(name);
        const Luau::SourceModule *source = impl_->frontend.getSourceModule(name);
        if (!module || source == nullptr)
            return std::nullopt;
        const Luau::Position position = toLuau(at);

        // util.double -> the property's location in util's own module.
        if (const Luau::AstExpr *expression = Luau::findExprAtPosition(*source, position)) {
            if (const auto *index = expression->as<Luau::AstExprIndexName>()) {
                if (const auto objectType = module->astTypes.find(index->expr)) {
                    const Luau::TypeId followed = Luau::follow(*objectType);
                    if (const auto *table = Luau::get<Luau::TableType>(followed)) {
                        const auto property = table->props.find(index->index.value);
                        if (property != table->props.end() && property->second.location &&
                            !table->definitionModuleName.empty())
                            return ScriptLocation{fs::path{table->definitionModuleName},
                                                  fromLuau(property->second.location->begin)};
                    }
                }
            }
        }
        // A local or global binding in this file.
        if (const auto binding = Luau::findBindingAtPosition(*module, *source, position))
            return ScriptLocation{fs::path{name}, fromLuau(binding->location.begin)};
        return std::nullopt;
    }
}
