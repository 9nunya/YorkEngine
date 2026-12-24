#ifndef YORK_EDITOR_EDITOR_APP_HXX
#define YORK_EDITOR_EDITOR_APP_HXX

#include <filesystem>
#include <chrono>
#include <future>
#include <functional>
#include <memory>
#include <compare>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <imgui.h>

#include "editor/commands.hxx"
#include "editor/documentation.hxx"
#include "editor/editor_config.hxx"
#include "editor/editor_log.hxx"
#include "editor/editor_session.hxx"
#include "engine/animation/motion_database.hxx"
#include "engine/core/engine.hxx"
#include "types/animation_data.hxx"
#include "ui/ui_context.hxx"

namespace york::engine { class AudioService; class MeshPartInstance; class World; }

namespace york::editor {
    class EditorApp;

    // One keyframe in the dope sheet, identified by what it animates and when.
    // Time is held as 1/10000 s ticks so selection survives float round trips.
    struct AnimationKeyId {
        std::string target;
        types::AnimationProperty property{};
        std::int64_t tick{};
        auto operator<=>(const AnimationKeyId &) const = default;
    };

    struct AnimationClipboardKey {
        std::string target;
        types::AnimationProperty property{};
        float offset{};
        glm::vec4 value{0.0f};
    };

    struct AppOptions {
        std::optional<std::filesystem::path> project;
        // Automated runs: hidden window, no persisted config or layout.
        bool hidden{};
        // Called at the start of every frame (tests drive the editor here).
        std::function<void(EditorApp &, int frame)> driver;
        // Called inside the ImGui frame, where button clicks and shortcuts
        // run their commands (tests reproduce real UI actions here).
        std::function<void(EditorApp &, int frame)> uiDriver;
        // Stop after this many frames (0 = until the window closes).
        int frameLimit{};
    };

    // YorkEditor (E0-E3): Studio-shaped shell over one Engine. With no
    // project open it shows the home screen (D6); with one it hosts an
    // EditorSession and the panels around it (D12).
    class EditorApp {
    public:
        explicit EditorApp(AppOptions options);
        ~EditorApp();

        EditorApp(const EditorApp &) = delete;
        EditorApp &operator=(const EditorApp &) = delete;

        int run();
        // One editor frame. `scriptPaused` frames come from inside a paused
        // script (debugger): UI and rendering only, no simulation or scripts.
        bool frame(bool scriptPaused = false);

        [[nodiscard]] engine::Engine &engine() noexcept { return engine_; }
        [[nodiscard]] EditorSession *session() noexcept { return session_.get(); }
        [[nodiscard]] EditorLog &log() noexcept { return log_; }
        [[nodiscard]] CommandRegistry &commands() noexcept { return commands_; }
        [[nodiscard]] ui::UiContext &ui() noexcept { return ui_; }
        [[nodiscard]] int frameCount() const noexcept { return frameCount_; }

        bool openProject(const std::filesystem::path &manifest);
        void closeProject();
        void requestQuit() { quitRequested_ = true; }

        // Runs `action` now, or after the user saved/discarded unsaved work.
        void withSavedWork(const std::string &what, std::function<void()> action);

    private:
        struct Panel {
            const char *id;
            const char *title;
            bool defaultVisible;
            bool visible;
        };


        // Shell
        void registerCommands();
        void drawMenuBar();
        void drawRibbon(float top, float height);
        void drawStatusBar(float height);
        void drawHome();
        void drawDialogs();

        // Documentation (F1): guides, tutorials, examples, and the generated
        // Luau API reference. Open helpers select the page before showing.
        void showDocumentation();
        void openDocumentation();
        void openDocumentationTopic(const std::string &id);
        void openDocumentationClass(const std::string &className);
        void buildDefaultLayout(ImGuiID dockspace, ImVec2 size);
        [[nodiscard]] Panel &panel(const char *id);
        void persistPanels();
        // Animation editor (Animation panel). Changes are Edit-mode only: a
        // preview poses joints directly and is not saved with the scene.
        void openAnimationEditor(const std::string &assetId, int clipIndex);
        void drawAnimationAuthoring();
        void startNewAnimation();
        void openAnimationAsset(const std::string &assetId);
        void saveAnimation();
        void refreshAnimationClip();
        void resetAnimationAuthoring();
        void resetAnimationView();
        void pushAnimationHistory();
        void undoAnimation();
        void redoAnimation();
        void updateAnimationPreview(float deltaSeconds);
        void stopAnimationPreview();
        void applyAnimationPreview();
        // Motion databases (.yorkmotion) in the Animation panel: browse and
        // preview ranges, edit their names, and import authored or glTF clips
        // as new ranges. Saving rewrites the asset in place, same asset ID.
        void openMotionAsset(const std::string &assetId);
        void drawAnimationMotion();
        void refreshMotionDatabase();
        void saveMotionDatabase();
        void duplicateMotionRange();
        void deleteMotionRange();
        void importMotionClip();
        void resetMotionEditor();
        void updateMotionPreview(float deltaSeconds);
        void stopMotionPreview();
        void applyMotionPreview();

        // Panels
        void drawExplorer();
        void drawProperties();
        void drawWorldTools();
        void drawViewport();
        void drawAnimation();
        void drawAssetManager();
        void drawOutput();
        void drawScripts();
        void drawDebugger();
        void drawDebugConsole();
        void drawDocumentation();

        // Viewport helpers
        void updateEditCamera(float deltaSeconds);
        void drawViewportOverlay(ImVec2 origin, ImVec2 size);
        void drawGizmo(ImVec2 origin, ImVec2 size);
        engine::Instance *pick(ImVec2 mouse, ImVec2 origin, ImVec2 size);

        void insertMenu(engine::Instance *parent);
        void importAssets(const std::vector<std::filesystem::path> &files);

        AppOptions options_;
        std::filesystem::path configDirectory_;
        EditorConfig config_;
        EditorLog log_;
        Documentation docs_;
        DocumentationState documentationState_;
        engine::Engine engine_;
        ui::UiContext ui_;
        std::unique_ptr<EditorSession> session_;
        CommandRegistry commands_;
        std::vector<Panel> panels_;
        // Work to run after the current frame (see frame()).
        void defer(std::function<void()> action) { deferred_.push_back(std::move(action)); }
        std::vector<std::function<void()>> deferred_;

        bool sculptEnabled_{};
        bool sculptLower_{};
        float sculptRadius_{25.0f};
        float sculptStrength_{10.0f};
        std::string ribbonTab_{"Home"};
        bool resetLayout_{};
        bool layoutBuilt_{};
        ImGuiID centerDock_{};
        bool quitRequested_{};
        // Script tab that had keyboard focus last frame. Plain-key shortcuts
        // are off while set (typing "2" types a 2 instead of picking Move),
        // and Save saves this script instead of the scene.
        ScriptDocument *focusedScript_{};
        int frameCount_{};
        double lastTime_{};

        // Viewport state shared between the panel, overlay and gizmo.
        struct ViewportState {
            ImVec2 origin{};
            ImVec2 size{};
            bool hovered{};
            bool focused{};
            bool looking{};
            bool gizmoActive{};
            bool sculpting{};
            std::optional<glm::vec2> sculptLastPoint;
            glm::mat4 view{1.0f};
            glm::mat4 projection{1.0f};
            float fps{};
            std::vector<std::pair<glm::vec3, glm::vec3>> contacts;
        } viewport_;
        // Contact points collected from the simulation for debug draw.
        std::vector<engine::Event<engine::physics::ContactEvent>::Connection> contactConnections_;
        // Listen for contacts only while the overlay can show them (visible,
        // expanded viewport with the Contacts toggle on); otherwise the
        // simulation skips its per-tick event pass.
        void syncContactListeners(bool wanted);

        // Dialog state
        std::function<void()> pendingAfterSave_;
        std::string pendingWhat_;
        bool openUnsavedDialog_{};
        bool openSaveSceneDialog_{};
        bool openNewProjectDialog_{};
        bool openNewScriptDialog_{};
        bool openRecoveryDialog_{};
        bool openAboutDialog_{};
        std::string nameInput_;
        engine::RunContext newScriptContext_{engine::RunContext::Shared};
        std::filesystem::path newProjectLocation_;
        std::string renameTarget_;
        engine::Instance *renaming_{};
        std::filesystem::path renamingScript_;
        std::string explorerFilter_;
        std::string propertyFilter_;
        std::string assetFilter_;
        std::string selectedAsset_;
        std::vector<engine::AssetRecord> assetRecords_;
        std::string assetScanError_;
        std::future<std::vector<engine::AssetRecord>> assetScan_;
        std::chrono::steady_clock::time_point nextAssetScan_{};
        bool assetScanComplete_{};
        // Preview of the selected asset: an uploaded image or model stats.
        std::string previewAsset_;
        std::shared_ptr<ui::UiImage> previewImage_;
        std::string previewSummary_;
        std::shared_ptr<types::VisualAssetBundle> previewModel_;
        float previewYaw_{0.7f};
        float previewPitch_{0.35f};
        bool previewRig_{true};
        std::unique_ptr<engine::World> previewAudioWorld_;
        std::unique_ptr<engine::AudioService> previewAudio_;
        // Animation panel: imported clips and an authored clip draft, plus the
        // scene rig a preview is posed on. Rigs are tracked by path, not
        // pointer: Stop rebuilds the World and an undo can remove one.
        enum class AnimationWorkspace { Authoring, Imported, Motion };
        AnimationWorkspace animationWorkspace_{AnimationWorkspace::Authoring};
        std::string animationAsset_;
        std::string animationModelAsset_;
        std::shared_ptr<types::VisualAssetBundle> animationModel_;
        std::shared_ptr<const engine::AnimationClip> animationClip_;
        int animationClipIndex_{-1};
        int animationRequestedClip_{-1};
        std::string animationError_;
        float animationTime_{};
        float animationSpeed_{1.0f};
        bool animationPlaying_{};
        bool animationLoop_{true};
        bool animationShowRig_{true};
        bool animationShowIncompatible_{};
        InstancePath animationRigPath_;
        std::vector<engine::AssetRecord> animationAssets_;
        std::chrono::steady_clock::time_point animationAssetsNextScan_{};
        // Authored clip. The draft is the source of truth; animationClip_ is
        // rebuilt from it for preview and runtime-equivalent timing.
        types::AnimationClipData animationDraft_;
        std::string animationAuthoredAsset_;
        std::string animationDraftPath_;
        bool animationDraftOpen_{};
        bool animationDraftDirty_{};
        bool animationConfirmClose_{};
        int animationJoint_{-1};
        int animationNewInterpolation_{1};
        std::string animationAuthorError_;
        std::string animationAuthorStatus_;
        std::vector<std::string> animationUndo_;
        std::vector<std::string> animationRedo_;
        // Snapshot captured when a pose drag starts, so a whole drag is one
        // undo step. Empty outside a drag.
        std::string animationEditBefore_;
        bool animationEditPushed_{};
        // Desired authoring rig, kept across Play/Stop and workspace switches.
        InstancePath animationAuthorRigPath_;
        // Motion database editor. The draft is authoritative; motionDatabase_
        // is rebuilt from it for preview and playback.
        bool motionOpen_{};
        std::string motionAsset_;
        std::string motionPath_;
        engine::MotionDatabase::Data motionDraft_;
        std::shared_ptr<const engine::MotionDatabase> motionDatabase_;
        bool motionDirty_{};
        bool motionConfirmClose_{};
        bool motionConfirmRevert_{};
        std::string motionError_;
        std::string motionStatus_;
        int motionRange_{-1};
        float motionTime_{};
        bool motionPlaying_{};
        bool motionLoop_{true};
        float motionSpeed_{1.0f};
        InstancePath motionRigPath_;
        InstancePath motionAuthorRigPath_;
        std::string motionImportAsset_;
        int motionImportClip_{};
        std::string motionImportName_;
        // Dope sheet: view, selection and drag state. Zoom is pixels per
        // second (0 fits the clip); scroll is the time at the left edge.
        float animationZoom_{};
        float animationScroll_{};
        float animationRowScroll_{};
        float animationTrackWidth_{210.0f};
        int animationFps_{30};
        bool animationSnap_{true};
        bool animationKeyedOnly_{};
        std::string animationTrackFilter_;
        std::set<std::uint32_t> animationExpanded_;
        std::set<AnimationKeyId> animationKeySelection_;
        std::vector<AnimationClipboardKey> animationClipboard_;
        enum class DopeDrag { None, Scrub, Keys, Box, Pan };
        DopeDrag animationDrag_{DopeDrag::None};
        types::AnimationClipData animationDragOrigin_;
        std::set<AnimationKeyId> animationDragSelection_;
        float animationDragAnchor_{};
        float animationDragStartTime_{};
        ImVec2 animationBoxStart_{};
        bool animationDragMoved_{};
        std::string animationContextTarget_;
        int animationContextProperty_{-1};
        // Set while the dope sheet has keyboard focus so Delete, Space and the
        // arrows edit keys instead of running scene commands.
        bool animationKeyboard_{};
        std::string outputFilter_;
        bool outputShow_[3]{true, true, true};
        std::uint64_t outputSeenRevision_{};
        std::string consoleInput_;
        std::vector<std::pair<std::string, std::string>> consoleHistory_;
        std::string watchInput_;
        // Property drags: value at drag start, so a drag is one undo step.
        std::optional<engine::reflection::PropertyValue> propertyDragStart_;
        std::string propertyDragName_;
    };
}

#endif // YORK_EDITOR_EDITOR_APP_HXX
