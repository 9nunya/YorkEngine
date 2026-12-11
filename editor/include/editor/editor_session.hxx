#ifndef YORK_EDITOR_EDITOR_SESSION_HXX
#define YORK_EDITOR_EDITOR_SESSION_HXX

#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <TextEditor.h>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include "editor/editor_config.hxx"
#include "editor/editor_log.hxx"
#include "editor/luau_language_service.hxx"
#include "editor/undo_stack.hxx"
#include "engine/core/engine.hxx"
#include "engine/project/asset_database.hxx"
#include "engine/project/project.hxx"
#include "engine/scripting/luau_runtime.hxx"

namespace york::editor {
    // D14 play-test modes. Pause is a flag on top of Play or Run.
    enum class PlayMode : std::uint8_t { Edit, Play, Run };
    enum class Tool : std::uint8_t { Select, Move, Rotate, Scale };

    struct DebugDrawOptions {
        bool shapes{true};
        bool contacts{true};
        bool joints{true};
        bool centerOfMass{false};
        bool velocity{false};
        bool grid{true};
    };

    // Fly camera for Edit and Run (D14: Run keeps the edit camera). It is a
    // detached CameraInstance, never part of the World, so it can't be
    // confused with the game's Observer camera (E1).
    struct EditCamera {
        glm::vec3 position{8.0f, 6.0f, 12.0f};
        float yaw{-2.55f};
        float pitch{-0.35f};
        std::unique_ptr<engine::CameraInstance> camera;

        [[nodiscard]] glm::quat rotation() const;
        [[nodiscard]] glm::vec3 forward() const;
        [[nodiscard]] glm::vec3 right() const;
        void apply();
    };

    // An open Luau buffer (D9: scripts are project files, disk is the source
    // of truth; the buffer is the user's unsaved view of it).
    struct ScriptDocument {
        std::filesystem::path path;
        std::string title;
        TextEditor editor;
        TextEditor::AutoCompleteConfig autocomplete;
        std::size_t savedUndoIndex{};
        std::filesystem::file_time_type diskTime{};
        bool externalChange{};
        bool focusRequested{};
        bool open{true};
        std::optional<int> gotoLine;
        std::vector<ScriptDiagnostic> diagnostics;
        bool analysisPending{true};
        double lastEdit{};

        [[nodiscard]] bool dirty() const { return editor.GetUndoIndex() != savedUndoIndex; }
    };

    // One open project (E0): scene document, selection, undoable edits,
    // play state, scripts, debugger and crash recovery. The Engine outlives
    // every session; opening another project builds a new session.
    class EditorSession final : public engine::LuauDebugHost {
    public:
        // Runs one UI-only frame while a script is paused in the debugger.
        // Returns false when the editor wants to leave the pause loop (quit).
        using PausedFrame = std::function<bool()>;

        EditorSession(engine::Engine &engine, engine::Project project, EditorLog &log, EditorConfig &config);
        ~EditorSession() override;

        EditorSession(const EditorSession &) = delete;
        EditorSession &operator=(const EditorSession &) = delete;

        [[nodiscard]] engine::Engine &engine() noexcept { return engine_; }
        [[nodiscard]] const engine::Project &project() const noexcept { return project_; }
        [[nodiscard]] engine::AssetDatabase &assets() noexcept { return assets_; }
        [[nodiscard]] EditorLog &log() noexcept { return log_; }
        [[nodiscard]] EditorConfig &config() noexcept { return config_; }
        [[nodiscard]] std::filesystem::path sourceRoot() const { return project_.resolve("src"); }

        // ---- scene document ---------------------------------------------
        [[nodiscard]] const std::optional<std::filesystem::path> &sceneFile() const noexcept { return sceneFile_; }
        [[nodiscard]] std::string sceneTitle() const;
        [[nodiscard]] bool sceneDirty() const noexcept { return undo_.dirty(); }
        [[nodiscard]] bool anythingDirty() const;
        void newScene();
        bool openScene(const std::filesystem::path &file);
        // False when the scene has never been saved (caller asks for a name).
        bool saveScene();
        bool saveSceneAs(const std::string &name);
        bool saveAll();
        void setStartupScene();

        // ---- selection ---------------------------------------------------
        [[nodiscard]] const std::vector<engine::Instance *> &selection() const noexcept { return selection_; }
        [[nodiscard]] engine::Instance *primarySelection() const;
        [[nodiscard]] bool isSelected(const engine::Instance &instance) const;
        void select(engine::Instance *instance, bool additive = false);
        void selectOnly(std::vector<engine::Instance *> instances);
        void clearSelection();
        void selectAll();

        // ---- undoable edits ----------------------------------------------
        [[nodiscard]] UndoStack &undo() noexcept { return undo_; }
        engine::Instance *insert(std::string_view className, engine::Instance *parent = nullptr,
                                 std::optional<glm::vec3> position = std::nullopt);
        // Inserts one MeshPart per mesh of an imported model asset.
        engine::Instance *insertMeshAsset(const std::string &assetId, glm::vec3 position);
        void deleteSelection();
        void duplicateSelection();
        void copySelection();
        void paste();
        [[nodiscard]] bool canPaste() const noexcept { return !clipboard_.empty(); }
        void groupSelection();
        void ungroupSelection();
        void rename(engine::Instance &instance, const std::string &name);
        // Moves instances under `parent` (at `index`, or appended).
        void reparent(const std::vector<engine::Instance *> &instances, engine::Instance &parent,
                      std::optional<std::size_t> index = std::nullopt);
        // Applies `value` and records one undo step returning to `before`.
        void setProperty(engine::Instance &instance, std::string_view property,
                         const engine::reflection::PropertyValue &value,
                         const engine::reflection::PropertyValue &before);
        // Live edits (gizmo drags, slider drags): apply without history; the
        // whole drag becomes one step at commitTransform / setProperty.
        void applyLive(engine::Instance &instance, std::string_view property,
                       const engine::reflection::PropertyValue &value);
        void beginTransform();
        void commitTransform(const std::string &label);
        [[nodiscard]] engine::reflection::PropertyContext propertyContext() { return engine_.propertyContext(); }

        // ---- play-test (D14) ------------------------------------------------
        [[nodiscard]] PlayMode mode() const noexcept { return mode_; }
        [[nodiscard]] bool paused() const noexcept { return paused_; }
        void play();
        // Play from UI code (buttons, menus, shortcuts). main.luau may hit a
        // breakpoint immediately, and the debugger then runs editor frames
        // of its own, which cannot happen inside the ImGui frame the click
        // came from. So the start is deferred to step(), after the frame.
        void requestPlay() noexcept { playRequested_ = true; }
        void run();
        void togglePause();
        void stop();
        // Advances the Engine for one frame according to the mode.
        void step(float deltaSeconds, bool viewportOwnsKeyboard, bool viewportOwnsMouse);
        // Camera the viewport renders from (nullptr = the game's Observer).
        [[nodiscard]] const engine::CameraInstance *renderCamera();

        EditCamera camera;
        Tool tool{Tool::Move};
        DebugDrawOptions debugDraw;
        bool localSpace{};

        // ---- scripts (D9, E3) -------------------------------------------------
        [[nodiscard]] std::vector<std::unique_ptr<ScriptDocument>> &documents() noexcept { return documents_; }
        ScriptDocument *openScript(const std::filesystem::path &path, std::optional<int> line = std::nullopt);
        // Opens a log reference like "controller.luau" relative to src/.
        bool openSourceReference(const std::string &file, int line);
        bool saveScript(ScriptDocument &document);
        // Closing a dirty buffer is the caller's decision (it asks first).
        void closeScript(ScriptDocument &document);
        // Creates src/<relativeName>.luau, stamping the run-context directive
        // for anything but Shared. Returns the path, or nothing on failure.
        std::optional<std::filesystem::path> createScript(const std::string &relativeName,
                                                          engine::RunContext context = engine::RunContext::Shared);
        bool renameScript(const std::filesystem::path &from, const std::string &newName);
        bool deleteScript(const std::filesystem::path &path);
        [[nodiscard]] std::vector<std::filesystem::path> scriptFiles() const;
        // Re-analyses changed buffers, checks disk for external edits.
        void updateScripts(double now);
        [[nodiscard]] LuauLanguageService *language() noexcept { return language_.get(); }
        // Source name the runtime gives a script ("controller/getup.luau").
        [[nodiscard]] std::string sourceName(const std::filesystem::path &path) const;
        [[nodiscard]] std::filesystem::path pathForSource(const std::string &source) const;

        // ---- debugger ----------------------------------------------------------
        void toggleBreakpoint(const std::filesystem::path &path, int line);
        [[nodiscard]] const std::set<int> &breakpoints(const std::filesystem::path &path) const;
        void clearBreakpoints();
        void setPausedFrame(PausedFrame frame) { pausedFrame_ = std::move(frame); }
        [[nodiscard]] const std::optional<engine::LuauPause> &scriptPause() const noexcept { return scriptPause_; }
        [[nodiscard]] int selectedFrame() const noexcept { return selectedFrame_; }
        void selectFrame(int frame);
        void resumeScript(engine::LuauResume resume);
        void requestScriptPause();
        [[nodiscard]] std::string evaluate(const std::string &expression);
        std::vector<std::string> watches;

        engine::LuauResume paused(const engine::LuauPause &pause) override;

        // ---- recovery (D8) and build ---------------------------------------------
        void autosaveTick(double now, bool force = false);
        [[nodiscard]] bool hasRecovery() const;
        void restoreRecovery();
        void discardRecovery();
        // Keep both: recovered copies are written beside the originals.
        void keepRecoveryAsCopies();
        bool build(const std::filesystem::path &output);

    private:
        void applyBreakpoints();
        // Runs `mutate` and records it as one undo step (Edit mode only).
        void recordEdit(const std::string &label, const std::function<void()> &mutate);
        [[nodiscard]] engine::Instance *defaultParent() const;
        void pruneSelection();
        void loadDocument(ScriptDocument &document);
        [[nodiscard]] std::filesystem::path recoveryDirectory() const;
        void restoreRecoveryInto(bool asCopies);

        engine::Engine &engine_;
        engine::Project project_;
        engine::AssetDatabase assets_;
        EditorLog &log_;
        EditorConfig &config_;
        std::optional<std::filesystem::path> sceneFile_;
        std::vector<engine::Instance *> selection_;
        UndoStack undo_;
        std::string clipboard_;
        // Undo stores whole-scene snapshots (the scene codec's own output):
        // references, child order and World properties come back exactly,
        // which per-operation inverses kept getting subtly wrong.
        [[nodiscard]] std::shared_ptr<const std::string> snapshot();
        void restore(const std::string &snapshot);
        void pushSnapshotAction(std::string label, std::shared_ptr<const std::string> before,
                                std::vector<InstancePath> selectionBefore);
        [[nodiscard]] std::vector<InstancePath> selectionPaths() const;
        void restoreSelection(const std::vector<InstancePath> &paths);
        std::shared_ptr<const std::string> transformBefore_;
        std::vector<InstancePath> transformSelection_;
        bool stopRequested_{};
        bool playRequested_{};

        PlayMode mode_{PlayMode::Edit};
        bool paused_{};
        std::string playSnapshot_;
        std::vector<InstancePath> selectionBeforePlay_;

        std::vector<std::unique_ptr<ScriptDocument>> documents_;
        std::unique_ptr<LuauLanguageService> language_;
        std::vector<engine::AssetRecord> completionAssets_;
        std::chrono::steady_clock::time_point nextAssetCompletionScan_{};
        double nextDiskCheck_{};

        std::map<std::filesystem::path, std::set<int>> breakpoints_;
        PausedFrame pausedFrame_;
        std::optional<engine::LuauPause> scriptPause_;
        std::optional<engine::LuauResume> resume_;
        int selectedFrame_{};

        double nextAutosave_{};
    };
}

#endif // YORK_EDITOR_EDITOR_SESSION_HXX
