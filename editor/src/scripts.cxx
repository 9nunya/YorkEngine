#include "editor/editor_app.hxx"

#include <algorithm>

#include <imgui_internal.h>

#include "ui/theme.hxx"
#include "ui/widgets.hxx"

namespace york::editor {
    namespace fs = std::filesystem;
    using ui::Icon;
    namespace theme = ui::theme;

    namespace {
        void drawVariable(const engine::LuauVariable &variable) {
            const ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_SpanAvailWidth |
                (variable.children.empty() ? ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen : 0);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            const bool open = ImGui::TreeNodeEx(variable.name.c_str(), flags);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(variable.value.c_str());
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", variable.type.c_str());
            if (open && !variable.children.empty()) {
                for (const auto &child : variable.children)
                    drawVariable(child);
                ImGui::TreePop();
            }
        }
    }

    // ---- script tabs (center dock, D12 / Q11: splittable) ----------------------------

    void EditorApp::drawScripts() {
        // Scripts open in the dock node that holds the Viewport, so a new tab
        // lands next to the scene; drag a tab to split.
        ImGuiID viewportDock = centerDock_;
        if (ImGuiWindow *viewport = ImGui::FindWindowByName("Viewport"); viewport && viewport->DockId != 0)
            viewportDock = viewport->DockId;

        ScriptDocument *closeRequest = nullptr;
        for (auto &owned : session_->documents()) {
            ScriptDocument &document = *owned;
            if (!document.open)
                continue;
            const std::string title = document.title + "###" + document.path.string();
            if (viewportDock != 0)
                ImGui::SetNextWindowDockID(viewportDock, ImGuiCond_FirstUseEver);
            if (document.focusRequested) {
                ImGui::SetNextWindowFocus();
                document.focusRequested = false;
            }
            bool keepOpen = true;
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
            const bool visible = ImGui::Begin(title.c_str(), &keepOpen,
                                              document.dirty() ? ImGuiWindowFlags_UnsavedDocument : ImGuiWindowFlags_None);
            ImGui::PopStyleVar();
            if (!keepOpen)
                closeRequest = &document;
            if (visible) {
                if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows))
                    focusedScript_ = &document;
                if (document.externalChange) {
                    // D8: external edit while the buffer is dirty.
                    ImGui::PushStyleColor(ImGuiCol_ChildBg, theme::vec4(theme::withAlpha(theme::kWarning, 0.15f)));
                    ImGui::BeginChild("##external", {0.0f, ImGui::GetFrameHeightWithSpacing() + 6.0f});
                    ImGui::SetCursorPos({8.0f, 4.0f});
                    ui::icon(Icon::Warning, theme::kWarning);
                    ImGui::SameLine();
                    ImGui::TextUnformatted("This file changed on disk.");
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Reload")) {
                        session_->closeScript(document);
                        ImGui::EndChild();
                        ImGui::PopStyleColor();
                        ImGui::End();
                        return;
                    }
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Keep my version"))
                        document.externalChange = false;
                    ImGui::EndChild();
                    ImGui::PopStyleColor();
                }
                if (document.gotoLine) {
                    const auto line = static_cast<std::size_t>(std::max(1, *document.gotoLine) - 1);
                    document.editor.SetCursor({line, 0});
                    document.editor.ScrollToLine(line, TextEditor::Scroll::alignMiddle);
                    document.editor.SetFocus();
                    document.gotoLine.reset();
                }
                // Go to definition: F12 or Ctrl/Cmd-click.
                const bool ctrlClick = ImGui::GetIO().KeyCtrl && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
                ImGui::PushFont(ui_.monoFont(), 0.0f);
                document.editor.Render("##code");
                ImGui::PopFont();
                if (focusedScript_ == &document && session_->language() &&
                    (ImGui::IsKeyPressed(ImGuiKey_F12) || (ctrlClick && ImGui::IsItemHovered()))) {
                    const auto cursor = document.editor.GetMainCursorPosition();
                    session_->language()->setDocument(document.path, document.editor.GetText());
                    if (const auto target = session_->language()->definition(
                            document.path, {static_cast<int>(cursor.line), static_cast<int>(cursor.index)}))
                        session_->openScript(target->path, target->position.line + 1);
                }
            }
            ImGui::End();
        }

        if (closeRequest != nullptr) {
            if (closeRequest->dirty()) {
                ScriptDocument *target = closeRequest;
                pendingWhat_ = "closing " + target->title;
                pendingAfterSave_ = [this, target] { session_->closeScript(*target); };
                // The generic dialog saves everything; that includes this one.
                openUnsavedDialog_ = true;
            } else {
                session_->closeScript(*closeRequest);
            }
        }
    }

    // ---- Debugger (E3) -------------------------------------------------------------

    void EditorApp::drawDebugger() {
        Panel &state = panel("debugger");
        if (!state.visible)
            return;
        if (!ImGui::Begin("Debugger", &state.visible)) {
            ImGui::End();
            return;
        }
        const auto &pause = session_->scriptPause();
        const auto tool = [this](const char *id, const Icon icon, const char *label) {
            ImGui::BeginDisabled(!commands_.isEnabled(id));
            if (ImGui::Button(label))
                commands_.run(id);
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_AllowWhenDisabled))
                if (const Command *command = commands_.find(id))
                    ui::tooltip(command->label, command->description, commands_.shortcutText(id));
            (void) icon;
            ImGui::SameLine();
        };
        tool("debug.continue", Icon::Continue, "Continue");
        tool("debug.stepOver", Icon::StepOver, "Step Over");
        tool("debug.stepInto", Icon::StepInto, "Step Into");
        tool("debug.stepOut", Icon::StepOut, "Step Out");
        tool("debug.break", Icon::Pause, "Break");
        bool breakOnError = config_.breakOnError;
        if (ImGui::Checkbox("Break on error", &breakOnError))
            commands_.run("debug.breakOnError");
        ImGui::Separator();

        if (!pause) {
            ImGui::TextDisabled(session_->mode() == PlayMode::Play ? "Running. Breakpoints pause here."
                                                                    : "Press Play to debug scripts.");
            ui::sectionLabel("Breakpoints");
            bool any = false;
            for (const fs::path &file : session_->scriptFiles()) {
                for (const int line : session_->breakpoints(file)) {
                    any = true;
                    ImGui::PushID((file.string() + std::to_string(line)).c_str());
                    ui::icon(Icon::Breakpoint, theme::kError);
                    ImGui::SameLine();
                    const std::string label = session_->sourceName(file) + ":" + std::to_string(line);
                    if (ImGui::Selectable(label.c_str()))
                        session_->openScript(file, line);
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Remove"))
                        session_->toggleBreakpoint(file, line);
                    ImGui::PopID();
                }
            }
            if (!any)
                ImGui::TextDisabled("No breakpoints. Click left of a line number in a script to add one.");
            ImGui::End();
            return;
        }

        if (pause->reason == engine::LuauPauseReason::Error) {
            ui::icon(Icon::Error, theme::kError);
            ImGui::SameLine();
            ImGui::TextWrapped("%s", pause->message.c_str());
        }
        if (ImGui::BeginTable("##debugLayout", 2, ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV)) {
            ImGui::TableNextColumn();
            ui::sectionLabel("Call stack");
            for (int index = 0; index < static_cast<int>(pause->frames.size()); ++index) {
                const auto &frame = pause->frames[static_cast<std::size_t>(index)];
                const std::string label = frame.function + "  " + frame.source + ":" + std::to_string(frame.line);
                ImGui::PushID(index);
                if (ImGui::Selectable(label.c_str(), index == session_->selectedFrame()))
                    session_->selectFrame(index);
                ImGui::PopID();
            }
            ImGui::Dummy({1.0f, 6.0f});
            ui::sectionLabel("Watches");
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ui::inputText("##watch", watchInput_, ImGuiInputTextFlags_EnterReturnsTrue) && !watchInput_.empty()) {
                session_->watches.push_back(watchInput_);
                watchInput_.clear();
            }
            std::optional<std::size_t> removeWatch;
            for (std::size_t i = 0; i < session_->watches.size(); ++i) {
                ImGui::PushID(static_cast<int>(i));
                ImGui::TextUnformatted(session_->watches[i].c_str());
                ImGui::SameLine();
                const std::string value = session_->evaluate(session_->watches[i]);
                ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(value.rfind("error:", 0) == 0 ? theme::kError : theme::kAccent));
                ImGui::TextUnformatted(value.c_str());
                ImGui::PopStyleColor();
                ImGui::SameLine();
                if (ImGui::SmallButton("x"))
                    removeWatch = i;
                ImGui::PopID();
            }
            if (removeWatch)
                session_->watches.erase(session_->watches.begin() + static_cast<std::ptrdiff_t>(*removeWatch));

            ImGui::TableNextColumn();
            ui::sectionLabel("Locals");
            const auto &frames = pause->frames;
            const int selected = std::clamp(session_->selectedFrame(), 0, static_cast<int>(frames.size()) - 1);
            if (!frames.empty() &&
                ImGui::BeginTable("##locals", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerH)) {
                ImGui::TableSetupColumn("Name");
                ImGui::TableSetupColumn("Value");
                ImGui::TableSetupColumn("Type");
                ImGui::TableHeadersRow();
                for (const auto &variable : frames[static_cast<std::size_t>(selected)].locals)
                    drawVariable(variable);
                ImGui::EndTable();
            }
            ImGui::EndTable();
        }
        ImGui::End();
    }

    // ---- Debug Console (E3: evaluation in the paused context) ------------------------

    void EditorApp::drawDebugConsole() {
        Panel &state = panel("console");
        if (!state.visible)
            return;
        if (!ImGui::Begin("Debug Console", &state.visible)) {
            ImGui::End();
            return;
        }
        const float input = ImGui::GetFrameHeightWithSpacing() + 4.0f;
        ImGui::BeginChild("##history", {0.0f, -input});
        for (const auto &[expression, result] : consoleHistory_) {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicDim));
            ImGui::Text("> %s", expression.c_str());
            ImGui::PopStyleColor();
            ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(result.rfind("error:", 0) == 0 ? theme::kError : theme::kCeramic));
            ImGui::TextWrapped("%s", result.c_str());
            ImGui::PopStyleColor();
        }
        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 4.0f)
            ImGui::SetScrollHereY(1.0f);
        ImGui::EndChild();
        const bool paused = session_->scriptPause().has_value();
        ImGui::SetNextItemWidth(-FLT_MIN);
        const char *hint = paused ? "Evaluate in the paused frame (locals are visible)"
                                  : "Pause a script (breakpoint or Break) to evaluate here";
        ImGui::BeginDisabled(!paused);
        const auto resize = [](ImGuiInputTextCallbackData *data) -> int {
            if (data->EventFlag == ImGuiInputTextFlags_CallbackResize) {
                auto *text = static_cast<std::string *>(data->UserData);
                text->resize(static_cast<std::size_t>(data->BufTextLen));
                data->Buf = text->data();
            }
            return 0;
        };
        if (ImGui::InputTextWithHint("##console", hint, consoleInput_.data(), consoleInput_.capacity() + 1,
                                     ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackResize, resize,
                                     &consoleInput_) && !consoleInput_.empty()) {
            consoleHistory_.emplace_back(consoleInput_, session_->evaluate(consoleInput_));
            consoleInput_.clear();
            ImGui::SetKeyboardFocusHere(-1);
        }
        ImGui::EndDisabled();
        ImGui::End();
    }
}
