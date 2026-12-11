#include "editor/editor_session.hxx"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <system_error>

#include <imgui.h>

#include "editor/game_builder.hxx"
#include "engine/scene/scene_document.hxx"
#include "simdjson.h"
#include "ui/luau_language.hxx"
#include "ui/theme.hxx"

namespace york::editor {
    namespace fs = std::filesystem;

    namespace {
        [[nodiscard]] double seconds() {
            using namespace std::chrono;
            static const auto start = steady_clock::now();
            return duration<double>(steady_clock::now() - start).count();
        }

        [[nodiscard]] fs::path normalPath(const fs::path &path) {
            std::error_code error;
            return fs::weakly_canonical(path, error);
        }

        [[nodiscard]] fs::file_time_type modified(const fs::path &path) {
            std::error_code error;
            const auto time = fs::last_write_time(path, error);
            return error ? fs::file_time_type{} : time;
        }

        [[nodiscard]] std::optional<std::string> readText(const fs::path &path) {
            std::ifstream file{path, std::ios::binary};
            if (!file)
                return std::nullopt;
            return std::string{std::istreambuf_iterator<char>{file}, {}};
        }

        [[nodiscard]] std::string quote(const std::string_view text) {
            std::string out = "\"";
            for (const char c : text) {
                if (c == '"' || c == '\\') out += '\\';
                out += c;
            }
            return out + "\"";
        }
    }

    // ---- script names ------------------------------------------------------------

    std::string EditorSession::sourceName(const fs::path &path) const {
        const fs::path relative = normalPath(path).lexically_relative(normalPath(sourceRoot()));
        return relative.empty() || relative.generic_string().starts_with("..")
            ? path.filename().generic_string() : relative.generic_string();
    }

    fs::path EditorSession::pathForSource(const std::string &source) const {
        std::error_code error;
        const fs::path underSource = sourceRoot() / source;
        if (fs::is_regular_file(underSource, error))
            return underSource;
        const fs::path underProject = project_.resolve(source);
        if (fs::is_regular_file(underProject, error))
            return underProject;
        return underSource;
    }

    std::vector<fs::path> EditorSession::scriptFiles() const {
        std::vector<fs::path> files;
        std::error_code error;
        for (fs::recursive_directory_iterator it{sourceRoot(), error}, end; !error && it != end; it.increment(error)) {
            const std::string name = it->path().filename().string();
            if (!name.empty() && name.front() == '.') {
                if (it->is_directory(error)) it.disable_recursion_pending();
                continue;
            }
            if (it->is_regular_file(error) && it->path().extension() == ".luau")
                files.push_back(it->path());
        }
        std::sort(files.begin(), files.end());
        return files;
    }

    // ---- documents -------------------------------------------------------------

    void EditorSession::loadDocument(ScriptDocument &document) {
        const auto text = readText(document.path);
        document.editor.SetText(text.value_or(""));
        document.savedUndoIndex = document.editor.GetUndoIndex();
        document.diskTime = modified(document.path);
        document.externalChange = false;
        document.analysisPending = true;
        if (language_)
            language_->setDocument(document.path, document.editor.GetText());
    }

    ScriptDocument *EditorSession::openScript(const fs::path &path, const std::optional<int> line) {
        const fs::path target = normalPath(path);
        for (auto &document : documents_) {
            if (document->path == target) {
                document->open = true;
                document->focusRequested = true;
                if (line) document->gotoLine = line;
                return document.get();
            }
        }
        std::error_code error;
        if (!fs::is_regular_file(target, error)) {
            log_.error(LogSource::Editor, "No such script: " + path.generic_string());
            return nullptr;
        }

        auto document = std::make_unique<ScriptDocument>();
        ScriptDocument &doc = *document;
        doc.path = target;
        doc.title = sourceName(target);
        doc.editor.SetLanguage(ui::luauLanguage());
        doc.editor.SetPalette(ui::codePalette());
        doc.editor.SetTabSize(4);
        doc.editor.SetInsertSpacesOnTabs(true);
        doc.editor.SetShowMatchingBrackets(true);
        doc.editor.SetCompletePairedGlyphs(true);
        loadDocument(doc);

        // Analysis follows the buffer, debounced so typing stays smooth.
        doc.editor.SetChangeCallback([this, &doc] {
            doc.analysisPending = true;
            doc.lastEdit = seconds();
        }, 0);

        // Completion straight from the embedded language service.
        doc.autocomplete.triggerDelay = std::chrono::milliseconds{120};
        doc.autocomplete.triggerInStrings = true;
        doc.autocomplete.callback = [this, &doc](TextEditor::AutoCompleteState &state) {
            state.suggestions.clear();
            if (!language_)
                return;
            language_->setDocument(doc.path, doc.editor.GetText());
            if (state.inString) {
                try {
                    // TextEditor positions count Unicode code points; the
                    // language service uses UTF-8 byte offsets.
                    const std::string text = doc.editor.GetText();
                    std::size_t lineStart = 0;
                    for (std::size_t i = 0; i < state.searchTermEnd.line; ++i) {
                        lineStart = text.find('\n', lineStart);
                        if (lineStart == std::string::npos) break;
                        ++lineStart;
                    }
                    if (lineStart == std::string::npos) return;
                    std::size_t cursor = lineStart;
                    for (std::size_t i = 0; i < state.searchTermEnd.index && cursor < text.size() &&
                                             text[cursor] != '\n'; ++i) {
                        ++cursor;
                        while (cursor < text.size() && (static_cast<unsigned char>(text[cursor]) & 0xc0) == 0x80)
                            ++cursor;
                    }
                    const auto completions = language_->completeAsset(
                        doc.path, {static_cast<int>(state.searchTermEnd.line), static_cast<int>(cursor - lineStart)});
                    // The widget replaces only the current word. For an ID
                    // already containing dashes, preserve the earlier part.
                    const std::size_t quote = text.find_last_of("\"'", cursor == 0 ? 0 : cursor - 1);
                    if (quote == std::string::npos || quote < lineStart) return;
                    const std::string prefix = text.substr(quote + 1, cursor - quote - 1);
                    for (const auto &completion : completions) {
                        if (prefix.size() > state.searchTerm.size() && completion.label.starts_with(prefix))
                            state.suggestions.push_back(completion.label.substr(prefix.size() - state.searchTerm.size()));
                        else if (prefix.size() == state.searchTerm.size())
                            state.suggestions.push_back(completion.label);
                    }
                } catch (const std::exception &error) {
                    log_.error(LogSource::Assets, std::string{"asset completion failed: "} + error.what());
                }
                return;
            }
            const auto completions = language_->complete(
                doc.path, {static_cast<int>(state.searchTermEnd.line), static_cast<int>(state.searchTermEnd.index)});
            for (const auto &completion : completions)
                if (completion.label.rfind(state.searchTerm, 0) == 0)
                    state.suggestions.push_back(completion.label);
        };
        doc.editor.SetAutoCompleteConfig(&doc.autocomplete);

        // Hover: the type of whatever is under the mouse.
        doc.editor.SetTextHoverCallback([this, &doc](TextEditor::PopupData &data) {
            if (!language_)
                return;
            const std::string text = language_->hover(
                doc.path, {static_cast<int>(data.pos.line), static_cast<int>(data.pos.index)});
            for (const auto &diagnostic : doc.diagnostics)
                if (diagnostic.start.line == static_cast<int>(data.pos.line)) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ui::theme::vec4(ui::theme::kError));
                    ImGui::TextUnformatted(diagnostic.message.c_str());
                    ImGui::PopStyleColor();
                }
            if (!text.empty()) {
                ImGui::TextUnformatted(text.c_str());
                ImGui::TextDisabled("F1: documentation");
            }
        });

        // Gutter: click to toggle a breakpoint (D9: breakpoints are buffer +
        // line); the paused line gets an arrow.
        doc.editor.SetLineDecorator(2, [this, &doc](TextEditor::Decorator &decorator) {
            const int line = static_cast<int>(decorator.line) + 1;
            const ImVec2 position = ImGui::GetCursorScreenPos();
            const float size = decorator.height;
            ImGui::InvisibleButton("##gutter", {decorator.width, size});
            if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
                toggleBreakpoint(doc.path, line);
            ImDrawList *list = ImGui::GetWindowDrawList();
            const ImVec2 center{position.x + size * 0.5f, position.y + size * 0.5f};
            if (breakpoints(doc.path).contains(line))
                list->AddCircleFilled(center, size * 0.3f, ui::theme::u32(ui::theme::kError));
            else if (ImGui::IsItemHovered())
                list->AddCircle(center, size * 0.3f, ui::theme::u32(ui::theme::withAlpha(ui::theme::kError, 0.5f)));
            if (scriptPause_ && !scriptPause_->frames.empty()) {
                const auto &frame = scriptPause_->frames[static_cast<std::size_t>(
                    std::clamp(selectedFrame_, 0, static_cast<int>(scriptPause_->frames.size()) - 1))];
                if (frame.line == line && normalPath(pathForSource(frame.source)) == doc.path) {
                    const float h = size * 0.35f;
                    list->AddTriangleFilled({center.x - h * 0.6f, center.y - h}, {center.x - h * 0.6f, center.y + h},
                                            {center.x + h, center.y}, ui::theme::u32(ui::theme::kWarning));
                }
            }
        });

        doc.focusRequested = true;
        doc.gotoLine = line;
        documents_.push_back(std::move(document));
        return &doc;
    }

    bool EditorSession::openSourceReference(const std::string &file, const int line) {
        fs::path path = pathForSource(file);
        std::error_code error;
        if (!fs::is_regular_file(path, error)) {
            // "src/main.luau" style references from the CLI.
            const fs::path alternative = project_.resolve(file);
            if (!fs::is_regular_file(alternative, error))
                return false;
            path = alternative;
        }
        return openScript(path, line) != nullptr;
    }

    bool EditorSession::saveScript(ScriptDocument &document) {
        try {
            std::string text = document.editor.GetText();
            engine::scene::writeFileAtomically(document.path, text);
        } catch (const std::exception &error) {
            log_.error(LogSource::Editor, "Cannot save " + document.title + ": " + error.what());
            return false;
        }
        document.savedUndoIndex = document.editor.GetUndoIndex();
        document.diskTime = modified(document.path);
        document.externalChange = false;
        if (language_)
            language_->fileChanged(document.path);
        log_.info(LogSource::Editor, "Saved " + document.title);
        return true;
    }

    void EditorSession::closeScript(ScriptDocument &document) {
        if (language_)
            language_->closeDocument(document.path);
        std::erase_if(documents_, [&](const auto &open) { return open.get() == &document; });
    }

    std::optional<fs::path> EditorSession::createScript(const std::string &relativeName,
                                                        const engine::RunContext context) {
        fs::path relative{relativeName};
        if (relativeName.empty() || relative.is_absolute() || relativeName.find("..") != std::string::npos) {
            log_.error(LogSource::Editor, "Script names are paths below src/, like combat/hitbox.");
            return std::nullopt;
        }
        if (relative.extension() != ".luau")
            relative += ".luau";
        const fs::path path = sourceRoot() / relative;
        std::error_code error;
        if (fs::exists(path, error)) {
            log_.error(LogSource::Editor, relative.generic_string() + " already exists.");
            return std::nullopt;
        }
        try {
            engine::scene::writeFileAtomically(path, engine::runContextDirectiveLine(context) +
                                                         "-- " + relative.stem().string() + "\n\nreturn {}\n");
        } catch (const std::exception &creationError) {
            log_.error(LogSource::Editor, std::string{"Cannot create the script: "} + creationError.what());
            return std::nullopt;
        }
        log_.info(LogSource::Editor, "Created src/" + relative.generic_string());
        openScript(path);
        return path;
    }

    bool EditorSession::renameScript(const fs::path &from, const std::string &newName) {
        fs::path relative{newName};
        if (newName.empty() || relative.is_absolute() || newName.find("..") != std::string::npos)
            return false;
        if (relative.extension() != ".luau")
            relative += ".luau";
        const fs::path to = sourceRoot() / relative;
        std::error_code error;
        if (fs::exists(to, error)) {
            log_.error(LogSource::Editor, relative.generic_string() + " already exists.");
            return false;
        }
        fs::create_directories(to.parent_path(), error);
        fs::rename(from, to, error);
        if (error) {
            log_.error(LogSource::Editor, "Cannot rename: " + error.message());
            return false;
        }
        const fs::path oldKey = normalPath(from);
        const fs::path newKey = normalPath(to);
        for (auto &document : documents_)
            if (document->path == oldKey) {
                if (language_) language_->closeDocument(oldKey);
                document->path = newKey;
                document->title = sourceName(newKey);
                if (language_) language_->setDocument(newKey, document->editor.GetText());
            }
        if (const auto found = breakpoints_.find(oldKey); found != breakpoints_.end()) {
            breakpoints_[newKey] = found->second;
            breakpoints_.erase(found);
        }
        log_.info(LogSource::Editor, "Renamed to src/" + relative.generic_string());
        return true;
    }

    bool EditorSession::deleteScript(const fs::path &path) {
        const fs::path key = normalPath(path);
        std::error_code error;
        fs::remove(path, error);
        if (error) {
            log_.error(LogSource::Editor, "Cannot delete: " + error.message());
            return false;
        }
        std::erase_if(documents_, [&](const auto &document) { return document->path == key; });
        breakpoints_.erase(key);
        if (language_) language_->closeDocument(key);
        log_.info(LogSource::Editor, "Deleted " + path.filename().string());
        return true;
    }

    void EditorSession::updateScripts(const double now) {
        if (now >= nextDiskCheck_) {
            nextDiskCheck_ = now + 1.0;
            for (auto &document : documents_) {
                const auto time = modified(document->path);
                if (time == document->diskTime || time == fs::file_time_type{})
                    continue;
                if (!document->dirty()) {
                    // Nobody would lose anything: follow the disk silently.
                    loadDocument(*document);
                    log_.info(LogSource::Editor, document->title + " changed on disk; reloaded");
                } else {
                    document->externalChange = true;
                    document->diskTime = time;
                }
            }
        }
        if (!language_)
            return;
        for (auto &document : documents_) {
            if (!document->analysisPending || now - document->lastEdit < 0.3)
                continue;
            language_->setDocument(document->path, document->editor.GetText());
            document->diagnostics = language_->diagnostics(document->path);
            document->analysisPending = false;
            document->editor.ClearMarkers();
            for (const auto &diagnostic : document->diagnostics)
                document->editor.AddMarker(static_cast<std::size_t>(diagnostic.start.line),
                                           ui::theme::u32(ui::theme::kError),
                                           ui::theme::u32(ui::theme::withAlpha(ui::theme::kError, 0.18f)),
                                           diagnostic.message, diagnostic.message);
        }
    }

    // ---- debugger ------------------------------------------------------------------

    const std::set<int> &EditorSession::breakpoints(const fs::path &path) const {
        static const std::set<int> none;
        const auto found = breakpoints_.find(normalPath(path));
        return found != breakpoints_.end() ? found->second : none;
    }

    void EditorSession::toggleBreakpoint(const fs::path &path, const int line) {
        auto &lines = breakpoints_[normalPath(path)];
        if (!lines.erase(line))
            lines.insert(line);
        applyBreakpoints();
    }

    void EditorSession::clearBreakpoints() {
        for (auto &[path, lines] : breakpoints_)
            lines.clear();
        applyBreakpoints();
        breakpoints_.clear();
    }

    void EditorSession::applyBreakpoints() {
        engine::LuauRuntime &runtime = engine_.scripting();
        runtime.setDebugHost(this);
        runtime.setBreakOnError(config_.breakOnError);
        for (const auto &[path, lines] : breakpoints_)
            runtime.setBreakpoints(sourceName(path), std::vector<int>(lines.begin(), lines.end()));
    }

    engine::LuauResume EditorSession::paused(const engine::LuauPause &pause) {
        scriptPause_ = pause;
        selectedFrame_ = 0;
        resume_.reset();
        if (!pause.frames.empty()) {
            const auto &frame = pause.frames.front();
            openScript(pathForSource(frame.source), frame.line);
            const char *why = pause.reason == engine::LuauPauseReason::Breakpoint ? "breakpoint"
                : pause.reason == engine::LuauPauseReason::Error ? "error"
                : pause.reason == engine::LuauPauseReason::Step ? "step" : "pause";
            log_.add(pause.reason == engine::LuauPauseReason::Error ? LogLevel::Error : LogLevel::Info,
                     LogSource::Script,
                     std::string{"Paused ("} + why + ") at " + frame.source + ":" + std::to_string(frame.line) +
                     (pause.message.empty() ? "" : ": " + pause.message));
        }
        // The script's call stack is below us: run UI-only frames until the
        // user picks how to continue.
        while (!resume_) {
            bool keepGoing = false;
            try {
                keepGoing = pausedFrame_ && pausedFrame_();
            } catch (const std::exception &error) {
                // Never strand the user in a pause nobody can resume.
                log_.error(LogSource::Editor, std::string{"Debugger frame failed, stopping the test: "} + error.what());
            }
            if (!keepGoing) {
                stopRequested_ = true;
                resume_ = engine::LuauResume::Continue;
            }
        }
        const engine::LuauResume result = *resume_;
        resume_.reset();
        scriptPause_.reset();
        if (stopRequested_) {
            // Leave without stopping again on the way out.
            engine_.scripting().setDebugHost(nullptr);
            return engine::LuauResume::Continue;
        }
        return result;
    }

    void EditorSession::selectFrame(const int frame) {
        if (!scriptPause_ || frame < 0 || frame >= static_cast<int>(scriptPause_->frames.size()))
            return;
        selectedFrame_ = frame;
        const auto &info = scriptPause_->frames[static_cast<std::size_t>(frame)];
        openScript(pathForSource(info.source), info.line);
    }

    void EditorSession::resumeScript(const engine::LuauResume resume) {
        if (scriptPause_)
            resume_ = resume;
    }

    void EditorSession::requestScriptPause() {
        if (mode_ == PlayMode::Play)
            engine_.scripting().requestPause();
    }

    std::string EditorSession::evaluate(const std::string &expression) {
        if (!scriptPause_)
            return "error: evaluation needs a paused script";
        return engine_.scripting().evaluate(expression, selectedFrame_);
    }

    // ---- recovery (D8) -------------------------------------------------------------

    fs::path EditorSession::recoveryDirectory() const {
        return project_.manifest.parent_path() / ".york" / "recovery";
    }

    void EditorSession::autosaveTick(const double now, const bool force) {
        if (!force && now < nextAutosave_)
            return;
        nextAutosave_ = now + std::max(10.0f, config_.autosaveSeconds);
        const fs::path directory = recoveryDirectory();
        std::error_code error;
        const bool sceneNeedsRecovery = sceneDirty();
        std::vector<ScriptDocument *> dirtyScripts;
        for (auto &document : documents_)
            if (document->dirty())
                dirtyScripts.push_back(document.get());
        if (!sceneNeedsRecovery && dirtyScripts.empty()) {
            fs::remove_all(directory, error);
            return;
        }
        // Recovery copies only; never the user's files (D8).
        try {
            fs::remove_all(directory, error);
            std::string manifest = "{\n  \"scene\": ";
            if (sceneNeedsRecovery) {
                const std::string text = mode_ == PlayMode::Edit ? *snapshot() : playSnapshot_;
                engine::scene::writeFileAtomically(directory / "scene.yorkscene", text);
                manifest += quote(sceneFile_ ? sceneFile_->generic_string() : std::string{});
            } else {
                manifest += "null";
            }
            manifest += ",\n  \"scripts\": [";
            for (std::size_t i = 0; i < dirtyScripts.size(); ++i) {
                const std::string relative = sourceName(dirtyScripts[i]->path);
                engine::scene::writeFileAtomically(directory / "scripts" / relative, dirtyScripts[i]->editor.GetText());
                manifest += (i ? ", " : "") + quote(relative);
            }
            manifest += "]\n}\n";
            engine::scene::writeFileAtomically(directory / "recovery.json", manifest);
        } catch (const std::exception &failure) {
            log_.warning(LogSource::Editor, std::string{"Autosave failed: "} + failure.what());
        }
    }

    bool EditorSession::hasRecovery() const {
        std::error_code error;
        return fs::is_regular_file(recoveryDirectory() / "recovery.json", error);
    }

    void EditorSession::restoreRecoveryInto(const bool asCopies) {
        const fs::path directory = recoveryDirectory();
        simdjson::dom::parser parser;
        simdjson::dom::element root;
        std::string text;
        try {
            text = engine::scene::readFile(directory / "recovery.json");
        } catch (const std::exception &) {
            return;
        }
        if (parser.parse(text).get(root) != simdjson::SUCCESS)
            return;

        std::string_view scenePath;
        const bool hasScene = root["scene"].get(scenePath) == simdjson::SUCCESS;
        if (hasScene) {
            const fs::path recovered = directory / "scene.yorkscene";
            if (asCopies) {
                const fs::path original = scenePath.empty() ? project_.resolve("scenes") / "Untitled.yorkscene"
                                                            : fs::path{std::string{scenePath}};
                const fs::path copy = original.parent_path() / (original.stem().string() + ".recovered.yorkscene");
                std::error_code error;
                fs::create_directories(copy.parent_path(), error);
                fs::copy_file(recovered, copy, fs::copy_options::overwrite_existing, error);
                log_.info(LogSource::Editor, "Recovered scene kept as " + copy.filename().string());
            } else {
                try {
                    auto before = snapshot();
                    auto selectionBefore = selectionPaths();
                    restore(engine::scene::readFile(recovered));
                    if (!scenePath.empty())
                        sceneFile_ = fs::path{std::string{scenePath}};
                    pushSnapshotAction("Restore recovered scene", std::move(before), std::move(selectionBefore));
                    log_.info(LogSource::Editor, "Restored the recovered scene (not saved yet)");
                } catch (const std::exception &error) {
                    log_.error(LogSource::Editor, std::string{"Cannot restore the scene: "} + error.what());
                }
            }
        }

        simdjson::dom::array scripts;
        if (root["scripts"].get(scripts) == simdjson::SUCCESS) {
            for (const simdjson::dom::element entry : scripts) {
                std::string_view relative;
                if (entry.get(relative) != simdjson::SUCCESS)
                    continue;
                const fs::path recovered = directory / "scripts" / std::string{relative};
                const fs::path original = sourceRoot() / std::string{relative};
                const auto content = readText(recovered);
                if (!content)
                    continue;
                if (asCopies) {
                    const fs::path copy = original.parent_path() / (original.stem().string() + ".recovered.luau");
                    try {
                        engine::scene::writeFileAtomically(copy, *content);
                        log_.info(LogSource::Editor, "Recovered script kept as " + sourceName(copy));
                    } catch (const std::exception &) {
                    }
                } else if (ScriptDocument *document = openScript(original)) {
                    // Loaded as an unsaved edit on top of the file on disk.
                    document->editor.SetText(*content);
                    document->analysisPending = true;
                    log_.info(LogSource::Editor, "Restored unsaved changes to " + document->title);
                }
            }
        }
    }

    void EditorSession::restoreRecovery() {
        restoreRecoveryInto(false);
        discardRecovery();
    }

    void EditorSession::keepRecoveryAsCopies() {
        restoreRecoveryInto(true);
        discardRecovery();
    }

    void EditorSession::discardRecovery() {
        std::error_code error;
        fs::remove_all(recoveryDirectory(), error);
    }

    // ---- build -----------------------------------------------------------------------

    bool EditorSession::build(const fs::path &outputFolder) {
        // Release game package (GameBuilder); saved files are what ships.
        return GameBuilder{project_, log_}.build(outputFolder).has_value();
    }
}
