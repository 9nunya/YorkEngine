#include "editor/editor_app.hxx"
#include "editor/runtime_bundle.hxx"
#include "engine/audio/audio_service.hxx"
#include "engine/core/world/world.hxx"
#include "editor/executable_path.hxx"
#include "editor/native_dialogs.hxx"

#include <algorithm>
#include <chrono>
#include <chrono>
#include <cstdlib>
#include <system_error>

#include <GLFW/glfw3.h>
#include <imgui_internal.h>
#include <utility>

#include "engine/platform/platform.hxx"
#include "engine/project/project.hxx"
#include "ui/theme.hxx"
#include "ui/widgets.hxx"

namespace york::editor {
    namespace fs = std::filesystem;
    using ui::Icon;
    namespace theme = ui::theme;

    namespace {
        [[nodiscard]] double seconds() {
            using namespace std::chrono;
            static const auto start = steady_clock::now();
            return duration<double>(steady_clock::now() - start).count();
        }

        // Engine must be initialized before the UI binds to its device.
        engine::Engine &initialized(engine::Engine &engine) {
            engine.initialize();
            return engine;
        }

        constexpr float kStatusHeight = 24.0f;

        // fonts/ beside the editor binary, else the build's download folder.
        [[nodiscard]] fs::path fontDirectory() {
            std::error_code error;
            for (const fs::path &candidate : {
                     fs::path{std::getenv("YORK_EDITOR_FONTS") ? std::getenv("YORK_EDITOR_FONTS") : ""},
                     executableDirectory() / "fonts",
                     runtimeBundleDirectory().value_or(fs::path{}) / "fonts",
#if defined(YORK_DEV_FONT_DIR)
                     fs::path{YORK_DEV_FONT_DIR},
#endif
                 })
                if (!candidate.empty() && fs::is_directory(candidate, error))
                    return candidate;
            return {};
        }
    }

    EditorApp::EditorApp(AppOptions options)
        : options_{std::move(options)},
          configDirectory_{options_.hidden ? fs::path{} : EditorConfig::directory()},
          config_{EditorConfig::load(configDirectory_)},
          engine_{{
              .windowWidth = 1600,
              .windowHeight = 960,
              .windowTitle = "YorkEditor",
              .ambientColor = {0.16f, 0.17f, 0.19f},
              .windowVisible = !options_.hidden,
          }},
          ui_{initialized(engine_).window(), engine_.visualEngine(), {
              .layoutFile = configDirectory_.empty() ? fs::path{} : configDirectory_ / "layout.ini",
              .fontDirectory = fontDirectory(),
          }} {
        panels_ = {
            {"explorer", "Explorer", true, true},
            {"properties", "Properties", true, true},
            {"world", "World Tools", true, true},
            {"viewport", "Viewport", true, true},
            {"animation", "Animation", true, true},
            {"assets", "Asset Manager", true, true},
            {"output", "Output", true, true},
            {"debugger", "Debugger", true, true},
            {"console", "Debug Console", true, true},
            {"documentation", "Documentation", false, false},
        };
        for (Panel &entry : panels_)
            if (const auto found = config_.panels.find(entry.id); found != config_.panels.end())
                entry.visible = found->second;
        docs_.loadDefinitions(LuauLanguageService::loadDefinitions().value_or(""));
        registerCommands();
        lastTime_ = seconds();
        if (options_.project)
            openProject(*options_.project);
    }

    EditorApp::~EditorApp() {
        syncContactListeners(false);
        previewAudio_.reset();
        previewAudioWorld_.reset();
        session_.reset();
        persistPanels();
        config_.save(configDirectory_);
    }

    EditorApp::Panel &EditorApp::panel(const char *id) {
        for (Panel &entry : panels_)
            if (std::string_view{entry.id} == id)
                return entry;
        return panels_.front();
    }

    void EditorApp::persistPanels() {
        for (const Panel &entry : panels_)
            config_.panels[entry.id] = entry.visible;
    }

    // ---- projects -------------------------------------------------------------

    bool EditorApp::openProject(const fs::path &manifest) {
        engine::Project project;
        try {
            project = engine::ProjectManager::open(manifest);
        } catch (const std::exception &error) {
            log_.error(LogSource::Editor, std::string{"Cannot open project: "} + error.what());
            return false;
        }
        focusedScript_ = nullptr;
        previewAudio_.reset();
        previewAudioWorld_.reset();
        if (assetScan_.valid()) assetScan_.wait();
        assetScan_ = {};
        assetRecords_.clear();
        assetScanError_.clear();
        assetScanComplete_ = false;
        nextAssetScan_ = {};
        selectedAsset_.clear();
        previewAsset_.clear();
        previewModel_.reset();
        previewImage_.reset();
        stopAnimationPreview();
        animationAssets_.clear();
        animationAssetsNextScan_ = {};
        animationAsset_.clear();
        animationModelAsset_.clear();
        animationModel_.reset();
        animationClip_.reset();
        animationClipIndex_ = -1;
        animationRequestedClip_ = -1;
        animationError_.clear();
        animationPlaying_ = false;
        resetAnimationAuthoring();
        resetMotionEditor();
        session_.reset();
        session_ = std::make_unique<EditorSession>(engine_, std::move(project), log_, config_);
        session_->setPausedFrame([this] { return frame(true); });
        glfwSetWindowTitle(engine_.window().nativeHandle(), ("YorkEditor | " + session_->project().name).c_str());
        if (session_->hasRecovery())
            openRecoveryDialog_ = true;
        config_.save(configDirectory_);
        return true;
    }

    void EditorApp::closeProject() {
        if (!session_)
            return;
        session_->stop();
        session_->discardRecovery();
        focusedScript_ = nullptr;
        previewAudio_.reset();
        previewAudioWorld_.reset();
        if (assetScan_.valid()) assetScan_.wait();
        assetScan_ = {};
        assetRecords_.clear();
        assetScanError_.clear();
        assetScanComplete_ = false;
        nextAssetScan_ = {};
        selectedAsset_.clear();
        previewAsset_.clear();
        previewModel_.reset();
        previewImage_.reset();
        stopAnimationPreview();
        animationAssets_.clear();
        animationAssetsNextScan_ = {};
        animationAsset_.clear();
        animationModelAsset_.clear();
        animationModel_.reset();
        animationClip_.reset();
        animationClipIndex_ = -1;
        animationRequestedClip_ = -1;
        animationError_.clear();
        animationPlaying_ = false;
        resetAnimationAuthoring();
        resetMotionEditor();
        session_.reset();
        engine_.configureProject({}, {});
        glfwSetWindowTitle(engine_.window().nativeHandle(), "YorkEditor");
        log_.info(LogSource::Editor, "Project closed");
    }

    void EditorApp::withSavedWork(const std::string &what, std::function<void()> action) {
        if (!session_ || !session_->anythingDirty()) {
            action();
            return;
        }
        pendingWhat_ = what;
        pendingAfterSave_ = std::move(action);
        openUnsavedDialog_ = true;
    }

    // ---- loop -----------------------------------------------------------------

    int EditorApp::run() {
        while (frame()) {
        }
        if (session_)
            session_->stop();
        return 0;
    }

    bool EditorApp::frame(const bool scriptPaused) {
        platform::Window::pollEvents();
        if (engine_.window().shouldClose()) {
            glfwSetWindowShouldClose(engine_.window().nativeHandle(), GLFW_FALSE);
            withSavedWork("quitting", [this] { quitRequested_ = true; });
        }
        const double now = seconds();
        const float deltaSeconds = static_cast<float>(now - lastTime_);
        lastTime_ = now;
        if (previewAudio_) previewAudio_->update(deltaSeconds);
        viewport_.fps = deltaSeconds > 0.0f ? viewport_.fps * 0.9f + (1.0f / deltaSeconds) * 0.1f : viewport_.fps;

        if (options_.driver)
            options_.driver(*this, frameCount_);

        // Files dropped from the OS: projects open, assets import (E2).
        if (auto dropped = engine_.window().consumeDroppedPaths(); !dropped.empty()) {
            std::vector<fs::path> assets;
            for (const std::string &path : dropped) {
                const fs::path file{path};
                if (file.extension() == ".yorkproj")
                    withSavedWork("opening a project", [this, file] { openProject(file); });
                else
                    assets.push_back(file);
            }
            if (!assets.empty() && session_)
                importAssets(assets);
        }

        ui_.beginFrame();
        commands_.processShortcuts(focusedScript_ == nullptr && !animationKeyboard_);
        focusedScript_ = nullptr;
        animationKeyboard_ = false;

        const ImGuiViewport *main = ImGui::GetMainViewport();
        drawMenuBar();
        const float top = main->WorkPos.y;
        if (session_) {
            const float ribbonHeight = std::round(ImGui::GetFontSize() * 6.0f);
            drawRibbon(top, ribbonHeight);
            drawStatusBar(kStatusHeight);
            const ImVec2 dockPos{main->WorkPos.x, top + ribbonHeight};
            const ImVec2 dockSize{main->WorkSize.x, main->WorkSize.y - ribbonHeight - kStatusHeight};
            const ImGuiID dockspace = ui_.dockspace(dockPos, dockSize);
            if (resetLayout_ || (!layoutBuilt_ && ImGui::DockBuilderGetNode(dockspace) != nullptr &&
                                 ImGui::DockBuilderGetNode(dockspace)->IsLeafNode() &&
                                 ImGui::DockBuilderGetNode(dockspace)->Windows.empty()))
                buildDefaultLayout(dockspace, dockSize);
            layoutBuilt_ = true;
            resetLayout_ = false;

            drawViewport();
            drawExplorer();
            drawProperties();
            drawWorldTools();
            drawAnimation();
            drawAssetManager();
            drawOutput();
            drawDebugger();
            drawDebugConsole();
            drawScripts();
        } else {
            drawHome();
        }
        drawDocumentation();
        drawDialogs();
        if (options_.uiDriver)
            options_.uiDriver(*this, frameCount_);
        ui_.endFrame();
        // Results of native dialogs (open project, build, import) run here,
        // outside the ImGui frame, so no panel sees the session change mid-draw.
        for (auto &action : std::exchange(deferred_, {}))
            action();

        if (session_) {
            if (!scriptPaused) {
                // Pose the preview before the step, so entering Play does not
                // have its first game pose wiped by the preview's stop/reset.
                updateAnimationPreview(deltaSeconds);
                updateMotionPreview(deltaSeconds);
                session_->step(deltaSeconds, viewport_.focused, viewport_.hovered);
                session_->autosaveTick(now);
            }
            session_->updateScripts(now);
            // Focus loss is also a recovery point (D8).
            if (!scriptPaused && !glfwGetWindowAttrib(engine_.window().nativeHandle(), GLFW_FOCUSED) &&
                !options_.hidden)
                session_->autosaveTick(now, false);
            engine_.render(session_->renderCamera());
        } else {
            engine_.render();
        }

        ++frameCount_;
        if (options_.frameLimit > 0 && frameCount_ >= options_.frameLimit)
            quitRequested_ = true;
        return !quitRequested_;
    }

    // ---- layout ---------------------------------------------------------------

    void EditorApp::buildDefaultLayout(const ImGuiID dockspace, const ImVec2 size) {
        // D12: Asset Manager left, Explorer/Properties as one tabbed group on
        // the right, splittable center for Viewport and scripts, Output /
        // Debugger / Debug Console below the center.
        ImGui::DockBuilderRemoveNodeChildNodes(dockspace);
        ImGui::DockBuilderSetNodeSize(dockspace, size);
        ImGuiID center = dockspace;
        const ImGuiID left = ImGui::DockBuilderSplitNode(center, ImGuiDir_Left, 0.17f, nullptr, &center);
        const ImGuiID right = ImGui::DockBuilderSplitNode(center, ImGuiDir_Right, 0.24f, nullptr, &center);
        const ImGuiID bottom = ImGui::DockBuilderSplitNode(center, ImGuiDir_Down, 0.27f, nullptr, &center);
        ImGui::DockBuilderDockWindow("Asset Manager", left);
                ImGui::DockBuilderDockWindow("Explorer", right);
        ImGui::DockBuilderDockWindow("Properties", right);
        ImGui::DockBuilderDockWindow("World Tools", right);
        ImGui::DockBuilderDockWindow("Animation", bottom);
        ImGui::DockBuilderDockWindow("Output", bottom);
        ImGui::DockBuilderDockWindow("Debugger", bottom);
        ImGui::DockBuilderDockWindow("Debug Console", bottom);
        ImGui::DockBuilderDockWindow("Documentation", bottom);
        ImGui::DockBuilderDockWindow("Viewport", center);
        ImGui::DockBuilderFinish(dockspace);
        centerDock_ = center;
        for (Panel &entry : panels_)
            entry.visible = entry.defaultVisible;
    }

    // ---- commands -------------------------------------------------------------

    void EditorApp::registerCommands() {
        const auto hasSession = [this] { return session_ != nullptr; };
        const auto editing = [this] { return session_ && session_->mode() == PlayMode::Edit; };
        const auto testing = [this] { return session_ && session_->mode() != PlayMode::Edit; };
        const auto scriptPaused = [this] { return session_ && session_->scriptPause().has_value(); };
        const auto hasSelection = [this] { return session_ && !session_->selection().empty(); };

        // File
        commands_.add({.id = "file.newProject", .label = "New Project...",
                       .description = "Create a project folder with src/main.luau.",
                       .run = [this] { withSavedWork("creating a project", [this] {
                           nameInput_ = "MyGame";
                           newProjectLocation_ = config_.recentProjects.empty()
                               ? [] { const fs::path home = engine::platform::homeDirectory();
                                      return home.empty() ? fs::path{"."} : home; }()
                               : config_.recentProjects.front().parent_path().parent_path();
                           openNewProjectDialog_ = true; }); }});
        commands_.add({.id = "file.openProject", .label = "Open Project...",
                       .description = "Open a .yorkproj file.",
                       .chord = ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_O,
                       .run = [this] { withSavedWork("opening a project", [this] {
                           std::string error;
                           if (auto chosen = chooseFile({{"York project", "yorkproj"}},
                                   config_.recentProjects.empty() ? fs::path{} : config_.recentProjects.front().parent_path(), &error))
                               defer([this, path = *chosen] { openProject(path); });
                           if (!error.empty()) log_.error(LogSource::Editor, error); }); }});
        commands_.add({.id = "file.closeProject", .label = "Close Project",
                       .description = "Back to the home screen.",
                       .run = [this] { withSavedWork("closing the project", [this] { closeProject(); }); }, .enabled = hasSession});
        commands_.add({.id = "file.newScene", .label = "New Scene",
                       .description = "Start an empty scene. Nothing is written until you save.",
                       .chord = ImGuiMod_Ctrl | ImGuiKey_N,
                       .run = [this] { withSavedWork("starting a new scene", [this] { session_->newScene(); }); }, .enabled = editing});
        commands_.add({.id = "file.openScene", .label = "Open Scene...",
                       .description = "Open a .yorkscene from scenes/.",
                       .chord = ImGuiMod_Ctrl | ImGuiKey_O,
                       .run = [this] { withSavedWork("opening a scene", [this] {
                           std::string error;
                           if (auto chosen = chooseFile({{"York scene", "yorkscene"}}, session_->project().resolve("scenes"), &error))
                               defer([this, path = *chosen] { if (session_) session_->openScene(path); });
                           if (!error.empty()) log_.error(LogSource::Editor, error); }); }, .enabled = editing});
        commands_.add({.id = "file.save", .label = "Save",
                       .description = "Save the focused script, or the scene.",
                       .chord = ImGuiMod_Ctrl | ImGuiKey_S,
                       .run = [this] {
                           if (focusedScript_ != nullptr) {
                               session_->saveScript(*focusedScript_);
                               return;
                           }
                           if (!session_->saveScene()) {
                               nameInput_ = "Main";
                               openSaveSceneDialog_ = true;
                           }
                       },
                       .enabled = hasSession});
        commands_.add({.id = "file.saveAll", .label = "Save All",
                       .description = "Save the scene and every open script.",
                       .chord = ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_S,
                       .run = [this] {
                           if (!session_->sceneFile() && session_->sceneDirty()) {
                               nameInput_ = "Main";
                               openSaveSceneDialog_ = true;
                           }
                           session_->saveAll();
                       }, .enabled = hasSession});
        commands_.add({.id = "file.saveSceneAs", .label = "Save Scene As...",
                       .description = "Save the scene under a new name in scenes/.",
                       .run = [this] { nameInput_ = session_->sceneTitle(); openSaveSceneDialog_ = true; }, .enabled = editing});
        commands_.add({.id = "file.setStartupScene", .label = "Use as Startup Scene",
                       .description = "Players load this scene before running main.luau.",
                       .run = [this] { session_->setStartupScene(); },
                       .enabled = [this] { return session_ && session_->sceneFile().has_value(); }});
        commands_.add({.id = "file.quit", .label = "Quit", .chord = ImGuiMod_Ctrl | ImGuiKey_Q,
                       .run = [this] { withSavedWork("quitting", [this] { quitRequested_ = true; }); }});

        // Edit
        commands_.add({.id = "edit.undo", .label = "Undo", .description = "Step back one edit.",
                       .chord = ImGuiMod_Ctrl | ImGuiKey_Z,
                       .run = [this] { session_->undo().undo(); },
                       .enabled = [this] { return session_ && session_->mode() == PlayMode::Edit && session_->undo().canUndo(); }});
        commands_.add({.id = "edit.redo", .label = "Redo", .description = "Reapply the edit you undid.",
                       .chord = ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_Z,
                       .run = [this] { session_->undo().redo(); },
                       .enabled = [this] { return session_ && session_->mode() == PlayMode::Edit && session_->undo().canRedo(); }});
        commands_.add({.id = "edit.duplicate", .label = "Duplicate", .description = "Copy the selection in place.",
                       .chord = ImGuiMod_Ctrl | ImGuiKey_D, .run = [this] { session_->duplicateSelection(); },
                       .enabled = hasSelection});
        commands_.add({.id = "edit.delete", .label = "Delete", .description = "Remove the selection.",
                       .chord = ImGuiKey_Delete, .run = [this] { session_->deleteSelection(); },
                       .enabled = hasSelection});
        commands_.add({.id = "edit.copy", .label = "Copy", .chord = ImGuiMod_Ctrl | ImGuiKey_C,
                       .run = [this] { session_->copySelection(); }, .enabled = hasSelection});
        commands_.add({.id = "edit.paste", .label = "Paste", .chord = ImGuiMod_Ctrl | ImGuiKey_V,
                       .run = [this] { session_->paste(); },
                       .enabled = [this] { return session_ && session_->canPaste(); }});
        commands_.add({.id = "edit.selectAll", .label = "Select All", .chord = ImGuiMod_Ctrl | ImGuiKey_A,
                       .run = [this] { session_->selectAll(); }, .enabled = hasSession});
        commands_.add({.id = "edit.group", .label = "Group", .description = "Wrap the selection in a Model.",
                       .chord = ImGuiMod_Ctrl | ImGuiKey_G, .run = [this] { session_->groupSelection(); },
                       .enabled = hasSelection});
        commands_.add({.id = "edit.ungroup", .label = "Ungroup", .description = "Unwrap selected Models.",
                       .chord = ImGuiMod_Ctrl | ImGuiKey_U, .run = [this] { session_->ungroupSelection(); },
                       .enabled = hasSelection});
        commands_.add({.id = "edit.rename", .label = "Rename", .chord = ImGuiKey_F2,
                       .run = [this] {
                           renaming_ = session_->primarySelection();
                           renameTarget_ = renaming_ ? renaming_->name() : std::string{};
                       }, .enabled = hasSelection});

        // Tools and snapping (D13)
        const auto tool = [this](const char *id, const char *label, const char *description, const Tool value,
                                 const ImGuiKey key) {
            commands_.add({.id = id, .label = label, .description = description, .chord = key,
                           .run = [this, value] { session_->tool = value; },
                           .enabled = [this] { return session_ != nullptr; },
                           .checked = [this, value] { return session_ && session_->tool == value; }});
        };
        tool("tool.select", "Select", "Click or box-pick Instances.", Tool::Select, ImGuiKey_1);
        tool("tool.move", "Move", "Drag an axis handle. Snaps to the move increment.", Tool::Move, ImGuiKey_2);
        tool("tool.rotate", "Rotate", "Drag a ring. Snaps to the rotate increment.", Tool::Rotate, ImGuiKey_3);
        tool("tool.scale", "Scale", "Drag a handle to resize.", Tool::Scale, ImGuiKey_4);
        commands_.add({.id = "tool.local", .label = "Local Space",
                       .description = "Move and rotate along the part's own axes instead of the world's.",
                       .chord = ImGuiMod_Ctrl | ImGuiKey_L,
                       .run = [this] { session_->localSpace = !session_->localSpace; }, .enabled = hasSession,
                       .checked = [this] { return session_ && session_->localSpace; }});
        commands_.add({.id = "insert.part", .label = "Part", .description = "Insert a 1 m block where the camera looks.",
                       .run = [this] { session_->insert("Part"); }, .enabled = hasSession});

        // Test (D14)
        commands_.add({.id = "test.play", .label = "Play",
                       .description = "Run physics and scripts in the viewport. Stop restores the scene.",
                       .chord = ImGuiKey_F5,
                       .run = [this] {
                           if (session_->scriptPause()) session_->resumeScript(engine::LuauResume::Continue);
                           else if (session_->mode() == PlayMode::Edit) session_->requestPlay();
                           else if (session_->paused()) session_->togglePause();
                       },
                       .enabled = [this] { return session_ && (session_->mode() == PlayMode::Edit || session_->paused() || session_->scriptPause()); },
                       .checked = [this] { return session_ && session_->mode() == PlayMode::Play; }});
        commands_.add({.id = "test.run", .label = "Run",
                       .description = "Physics only. No scripts run, the camera stays where it is.",
                       .chord = ImGuiKey_F8, .run = [this] { session_->run(); }, .enabled = editing,
                       .checked = [this] { return session_ && session_->mode() == PlayMode::Run; }});
        commands_.add({.id = "test.pause", .label = "Pause", .description = "Freeze the simulation. You can still inspect.",
                       .chord = ImGuiKey_F6, .run = [this] { session_->togglePause(); }, .enabled = testing,
                       .checked = [this] { return session_ && session_->paused(); }});
        commands_.add({.id = "test.stop", .label = "Stop", .description = "End the test and restore the pre-play scene.",
                       .chord = ImGuiMod_Shift | ImGuiKey_F5, .run = [this] { session_->stop(); }, .enabled = testing});

        // Debug (E3)
        commands_.add({.id = "debug.continue", .label = "Continue", .description = "Resume the paused script.",
                       .chord = ImGuiKey_F9, .run = [this] { session_->resumeScript(engine::LuauResume::Continue); },
                       .enabled = scriptPaused});
        commands_.add({.id = "debug.stepOver", .label = "Step Over", .description = "Run to the next line in this function.",
                       .chord = ImGuiKey_F10, .run = [this] { session_->resumeScript(engine::LuauResume::StepOver); },
                       .enabled = scriptPaused});
        commands_.add({.id = "debug.stepInto", .label = "Step Into", .description = "Follow the next call.",
                       .chord = ImGuiKey_F11, .run = [this] { session_->resumeScript(engine::LuauResume::StepInto); },
                       .enabled = scriptPaused});
        commands_.add({.id = "debug.stepOut", .label = "Step Out", .description = "Run until this function returns.",
                       .chord = ImGuiMod_Shift | ImGuiKey_F11, .run = [this] { session_->resumeScript(engine::LuauResume::StepOut); },
                       .enabled = scriptPaused});
        commands_.add({.id = "debug.break", .label = "Break", .description = "Pause the running script where it is.",
                       .run = [this] { session_->requestScriptPause(); },
                       .enabled = [this] { return session_ && session_->mode() == PlayMode::Play && !session_->scriptPause(); }});
        commands_.add({.id = "debug.breakOnError", .label = "Break on Error",
                       .description = "Pause on unhandled script errors with the stack intact.",
                       .run = [this] {
                           config_.breakOnError = !config_.breakOnError;
                           if (session_) engine_.scripting().setBreakOnError(config_.breakOnError);
                       },
                       .checked = [this] { return config_.breakOnError; }});
        commands_.add({.id = "debug.clearBreakpoints", .label = "Clear All Breakpoints",
                       .run = [this] { session_->clearBreakpoints(); }, .enabled = hasSession});

        // Assets, build, view
        commands_.add({.id = "assets.import", .label = "Import...",
                       .description = "Copy files into assets/source and give them stable IDs.",
                       .chord = ImGuiMod_Ctrl | ImGuiKey_I,
                       .run = [this] {
                           std::string error;
                           auto chosen = chooseFiles({{"Assets", "gltf,glb,obj,png,jpg,jpeg,tga,bmp,wav,ogg,mp3,flac,ttf,otf,yorkanim,yorkmotion"}}, {}, &error);
                           if (!chosen.empty())
                               defer([this, files = std::move(chosen)] { importAssets(files); });
                           if (!error.empty()) log_.error(LogSource::Editor, error);
                       }, .enabled = hasSession});
        commands_.add({.id = "script.new", .label = "New Script...", .description = "Create a .luau module in src/.", .run = [this] { nameInput_ = "module"; openNewScriptDialog_ = true; },
                       .enabled = hasSession});
        commands_.add({.id = "build.build", .label = "Build...",
                       .description = "Build a standalone Release game (a native app) into a folder you choose.",
                       .chord = ImGuiMod_Ctrl | ImGuiKey_B,
                       .run = [this] { withSavedWork("building", [this] {
                           std::string error;
                           if (auto chosen = chooseFolder(session_->project().manifest.parent_path().parent_path(), &error))
                               defer([this, folder = *chosen] { if (session_) session_->build(folder); });
                           if (!error.empty()) log_.error(LogSource::Editor, error);
                       }); }, .enabled = editing});
        commands_.add({.id = "view.resetLayout", .label = "Reset Layout",
                       .description = "Put every panel back where it started.", .run = [this] { resetLayout_ = true; }});
        // Help (F1): guides, tutorials, examples, and the generated Luau API.
        commands_.add({.id = "help.documentation", .label = "Documentation",
                       .description = "Open the guide or Luau reference for what you are doing.",
                       .chord = ImGuiKey_F1, .run = [this] { openDocumentation(); }});
        commands_.add({.id = "help.guides", .label = "Guides and Tutorials",
                       .description = "Browse the editor, engine, and tutorial guides.",
                       .run = [this] { openDocumentationTopic("welcome"); }});
        commands_.add({.id = "help.engine", .label = "Engine Overview",
                       .description = "How the engine is layered and what one frame does.",
                       .run = [this] { openDocumentationTopic("engine-overview"); }});
        commands_.add({.id = "help.luau", .label = "Luau API Reference",
                       .description = "Search every class, member, global, enum, and type exposed to Luau.",
                       .run = [this] { showDocumentation(); documentationState_.openOverview(); }});
        commands_.add({.id = "help.examples", .label = "Examples and Cookbook",
                       .description = "Copyable Luau snippets for common tasks.",
                       .run = [this] { openDocumentationTopic("cookbook"); }});
        commands_.add({.id = "help.shortcuts", .label = "Keyboard Shortcuts",
                       .description = "Every editor shortcut in one table.",
                       .run = [this] { openDocumentationTopic("shortcuts"); }});
        commands_.add({.id = "help.about", .label = "About YorkEditor", .run = [this] { openAboutDialog_ = true; }});
    }

    // ---- menu bar and ribbon tabs ----------------------------------------------

    void EditorApp::drawMenuBar() {
        if (!ImGui::BeginMainMenuBar())
            return;
        const ImVec2 barMin = ImGui::GetWindowPos();
        const ImVec2 barMax{barMin.x + ImGui::GetWindowWidth(), barMin.y + ImGui::GetWindowHeight()};
        ui::brushedSteel(ImGui::GetWindowDrawList(), barMin, barMax);
        ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicDim));
        ImGui::TextUnformatted("YORK");
        ImGui::PopStyleColor();

        if (ImGui::BeginMenu("File")) {
            commands_.menuItem("file.newProject");
            commands_.menuItem("file.openProject");
            if (ImGui::BeginMenu("Open Recent", !config_.recentProjects.empty())) {
                for (const fs::path &recent : config_.recentProjects)
                    if (ImGui::MenuItem(recent.parent_path().filename().string().c_str(), nullptr, false,
                                        fs::exists(recent))) {
                        const fs::path target = recent;
                        withSavedWork("opening a project", [this, target] { openProject(target); });
                    }
                ImGui::EndMenu();
            }
            commands_.menuItem("file.closeProject");
            ImGui::Separator();
            commands_.menuItem("file.newScene");
            commands_.menuItem("file.openScene");
            commands_.menuItem("file.save");
            commands_.menuItem("file.saveAll");
            commands_.menuItem("file.saveSceneAs");
            commands_.menuItem("file.setStartupScene");
            ImGui::Separator();
            commands_.menuItem("file.quit");
            ImGui::EndMenu();
        }
        if (session_ && ImGui::BeginMenu("Edit")) {
            commands_.menuItem("edit.undo");
            commands_.menuItem("edit.redo");
            ImGui::Separator();
            commands_.menuItem("edit.copy");
            commands_.menuItem("edit.paste");
            commands_.menuItem("edit.duplicate");
            commands_.menuItem("edit.delete");
            commands_.menuItem("edit.rename");
            ImGui::Separator();
            commands_.menuItem("edit.selectAll");
            commands_.menuItem("edit.group");
            commands_.menuItem("edit.ungroup");
            ImGui::EndMenu();
        }
        if (session_ && ImGui::BeginMenu("Assets")) {
            commands_.menuItem("assets.import");
            commands_.menuItem("script.new");
            ImGui::EndMenu();
        }
        if (session_ && ImGui::BeginMenu("Scene")) {
            insertMenu(nullptr);
            ImGui::EndMenu();
        }
        if (session_ && ImGui::BeginMenu("Build")) {
            commands_.menuItem("build.build");
            ImGui::EndMenu();
        }
        if (session_ && ImGui::BeginMenu("Debug")) {
            commands_.menuItem("debug.continue");
            commands_.menuItem("debug.stepOver");
            commands_.menuItem("debug.stepInto");
            commands_.menuItem("debug.stepOut");
            commands_.menuItem("debug.break");
            ImGui::Separator();
            commands_.menuItem("debug.breakOnError");
            commands_.menuItem("debug.clearBreakpoints");
            ImGui::EndMenu();
        }
        if (session_ && ImGui::BeginMenu("Window")) {
            for (Panel &entry : panels_)
                if (ImGui::MenuItem(entry.title, nullptr, &entry.visible))
                    persistPanels();
            ImGui::Separator();
            commands_.menuItem("view.resetLayout");
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Help")) {
            commands_.menuItem("help.documentation");
            ImGui::Separator();
            commands_.menuItem("help.guides");
            commands_.menuItem("help.engine");
            commands_.menuItem("help.luau");
            commands_.menuItem("help.examples");
            commands_.menuItem("help.shortcuts");
            ImGui::Separator();
            commands_.menuItem("help.about");
            ImGui::EndMenu();
        }

        // Ribbon tabs (D11) share the menu bar row.
        if (session_) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetFontSize() * 1.5f);
            for (const char *tab : {"Home", "Model", "Test", "View"}) {
                const bool active = ribbonTab_ == tab;
                const ImVec2 min = ImGui::GetCursorScreenPos();
                ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(active ? theme::kCeramic : theme::kCeramicDim));
                if (ImGui::Selectable(tab, false, ImGuiSelectableFlags_None, ImGui::CalcTextSize(tab)))
                    ribbonTab_ = tab;
                ImGui::PopStyleColor();
                if (active) {
                    const float width = ImGui::CalcTextSize(tab).x;
                    ImGui::GetWindowDrawList()->AddLine({min.x, barMax.y - 2.0f}, {min.x + width, barMax.y - 2.0f},
                                                        theme::u32(theme::kAccent), 2.0f);
                }
                ImGui::SameLine(0.0f, ImGui::GetFontSize() * 1.2f);
            }
            const std::string title = session_->project().name + "  /  " + session_->sceneTitle() +
                                      (session_->sceneDirty() ? " *" : "");
            const float width = ImGui::CalcTextSize(title.c_str()).x;
            ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), ImGui::GetWindowWidth() - width - 12.0f));
            ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicFaint));
            ImGui::TextUnformatted(title.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::EndMainMenuBar();
    }

    namespace {
        // A labelled ribbon group: contents, then the dim caption below.
        template <typename Body>
        void ribbonGroup(const char *label, Body body) {
            ImGui::BeginGroup();
            const float startX = ImGui::GetCursorPosX();
            body();
            const float width = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x - startX;
            ImGui::SetCursorPosX(startX + std::max(0.0f, (width - ImGui::CalcTextSize(label).x) * 0.5f));
            ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicFaint));
            ImGui::PushFont(nullptr, ImGui::GetFontSize() * 0.85f);
            ImGui::TextUnformatted(label);
            ImGui::PopFont();
            ImGui::PopStyleColor();
            ImGui::EndGroup();
            ImGui::SameLine(0.0f, 10.0f);
            const ImVec2 position = ImGui::GetCursorScreenPos();
            ImGui::GetWindowDrawList()->AddLine({position.x, position.y + 4.0f},
                                                {position.x, position.y + ImGui::GetContentRegionAvail().y - 4.0f},
                                                theme::u32(theme::kSeam));
            ImGui::Dummy({1.0f, 1.0f});
            ImGui::SameLine(0.0f, 10.0f);
        }
    }

    void EditorApp::drawRibbon(const float top, const float height) {
        const ImGuiViewport *main = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos({main->WorkPos.x, top});
        ImGui::SetNextWindowSize({main->WorkSize.x, height});
        ImGui::SetNextWindowViewport(main->ID);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {10.0f, 6.0f});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, theme::vec4(theme::withAlpha(theme::kSteel2, 0.0f)));
        ImGui::Begin("##Ribbon", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);
        const ImVec2 min = ImGui::GetWindowPos();
        ui::brushedSteel(ImGui::GetWindowDrawList(), min, {min.x + ImGui::GetWindowWidth(), min.y + height});

        const auto button = [this](const char *id, const Icon icon, const char *label,
                                   const theme::Color tint = theme::kCeramic) {
            const Command *command = commands_.find(id);
            if (command == nullptr)
                return;
            const std::string shortcut = commands_.shortcutText(id);
            if (ui::ribbonButton({.id = id, .icon = icon, .label = label,
                                  .tooltipTitle = command->label.c_str(),
                                  .tooltipBody = command->description.c_str(),
                                  .shortcut = shortcut.c_str(),
                                  .pressed = commands_.isChecked(id),
                                  .enabled = commands_.isEnabled(id),
                                  .iconColor = tint}))
                commands_.run(id);
            ImGui::SameLine(0.0f, 2.0f);
        };
        const auto tools = [&] {
            ribbonGroup("Tools", [&] {
                button("tool.select", Icon::Select, "Select");
                button("tool.move", Icon::Move, "Move");
                button("tool.rotate", Icon::Rotate, "Rotate");
                button("tool.scale", Icon::Scale, "Scale");
                ImGui::NewLine();
            });
        };
        const auto snap = [&] {
            ribbonGroup("Snap", [&] {
                ImGui::BeginGroup();
                ImGui::Checkbox("##moveSnap", &config_.moveSnapEnabled);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5.0f);
                ImGui::DragFloat("Move", &config_.moveSnap, 0.01f, 0.01f, 100.0f, "%.2f m");
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
                    ui::tooltip("Move snap", "Positions snap to this increment while dragging.");
                ImGui::Checkbox("##rotateSnap", &config_.rotateSnapEnabled);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5.0f);
                ImGui::DragFloat("Rotate", &config_.rotateSnap, 0.5f, 1.0f, 180.0f, "%.0f°");
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
                    ui::tooltip("Rotate snap", "Rotations snap to this angle while dragging.");
                ImGui::EndGroup();
            });
        };
        const auto testControls = [&](const bool withPause) {
            ribbonGroup("Test", [&] {
                button("test.play", Icon::Play, session_->scriptPause() ? "Continue" : "Play", theme::kSuccess);
                button("test.run", Icon::Run, "Run", theme::kInfo);
                if (withPause)
                    button("test.pause", Icon::Pause, "Pause", theme::kWarning);
                button("test.stop", Icon::Stop, "Stop", theme::kError);
                ImGui::NewLine();
            });
        };

        if (ribbonTab_ == "Home") {
            ribbonGroup("File", [&] {
                button("file.save", Icon::Save, "Save");
                button("edit.undo", Icon::Undo, "Undo");
                button("edit.redo", Icon::Redo, "Redo");
                ImGui::NewLine();
            });
            ribbonGroup("Edit", [&] {
                button("edit.duplicate", Icon::Duplicate, "Duplicate");
                button("edit.delete", Icon::Delete, "Delete");
                ImGui::NewLine();
            });
            tools();
            snap();
            ribbonGroup("Insert", [&] {
                button("insert.part", Icon::Part, "Part");
                ImGui::NewLine();
            });
            testControls(false);
        } else if (ribbonTab_ == "Model") {
            tools();
            snap();
            ribbonGroup("Insert", [&] {
                button("insert.part", Icon::Part, "Part");
                ImGui::NewLine();
            });
            ribbonGroup("Arrange", [&] {
                button("edit.group", Icon::Group, "Group");
                button("edit.ungroup", Icon::Model, "Ungroup");
                button("tool.local", Icon::Align, "Local");
                ImGui::NewLine();
            });
        } else if (ribbonTab_ == "Test") {
            testControls(true);
            ribbonGroup("Debug", [&] {
                button("debug.continue", Icon::Continue, "Continue", theme::kSuccess);
                button("debug.stepOver", Icon::StepOver, "Over");
                button("debug.stepInto", Icon::StepInto, "Into");
                button("debug.stepOut", Icon::StepOut, "Out");
                button("debug.break", Icon::Pause, "Break");
                button("debug.breakOnError", Icon::Error, "On Error", theme::kError);
                ImGui::NewLine();
            });
            ribbonGroup("Build", [&] {
                button("build.build", Icon::Build, "Build");
                ImGui::NewLine();
            });
        } else {
            ribbonGroup("Panels", [&] {
                for (Panel &entry : panels_) {
                    if (ui::ribbonButton({.id = entry.id, .icon = Icon::Panel, .label = entry.title,
                                          .tooltipTitle = entry.title, .tooltipBody = "Show or hide this panel.",
                                          .pressed = entry.visible})) {
                        entry.visible = !entry.visible;
                        persistPanels();
                    }
                    ImGui::SameLine(0.0f, 2.0f);
                }
                ImGui::NewLine();
            });
            ribbonGroup("Viewport", [&] {
                if (ui::ribbonButton({.id = "grid", .icon = Icon::Grid, .label = "Grid", .tooltipTitle = "Grid",
                                      .tooltipBody = "Floor grid, 1 m cells.", .pressed = session_->debugDraw.grid}))
                    session_->debugDraw.grid = !session_->debugDraw.grid;
                ImGui::SameLine(0.0f, 2.0f);
                if (ui::ribbonButton({.id = "shapes", .icon = Icon::Wireframe, .label = "Shapes",
                                      .tooltipTitle = "Collision shapes", .tooltipBody = "Draw every collider as a wireframe.",
                                      .pressed = session_->debugDraw.shapes}))
                    session_->debugDraw.shapes = !session_->debugDraw.shapes;
                ImGui::SameLine(0.0f, 2.0f);
                if (ui::ribbonButton({.id = "joints", .icon = Icon::Constraint, .label = "Joints",
                                      .tooltipTitle = "Joints and constraints", .tooltipBody = "Attachment anchors and links.",
                                      .pressed = session_->debugDraw.joints}))
                    session_->debugDraw.joints = !session_->debugDraw.joints;
                ImGui::NewLine();
            });
            ribbonGroup("Layout", [&] {
                button("view.resetLayout", Icon::Reset, "Reset");
                ImGui::NewLine();
            });
        }
        ImGui::End();
    }

    void EditorApp::drawStatusBar(const float height) {
        const ImGuiViewport *main = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos({main->WorkPos.x, main->WorkPos.y + main->WorkSize.y - height});
        ImGui::SetNextWindowSize({main->WorkSize.x, height});
        ImGui::SetNextWindowViewport(main->ID);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {10.0f, 3.0f});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::Begin("##StatusBar", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
        ImGui::PopStyleVar(2);
        const ImVec2 min = ImGui::GetWindowPos();
        ui::brushedSteel(ImGui::GetWindowDrawList(), min, {min.x + ImGui::GetWindowWidth(), min.y + height});

        theme::Color modeColor = theme::kCeramicFaint;
        const char *modeLabel = "Edit";
        if (session_->scriptPause()) {
            modeColor = theme::kWarning;
            modeLabel = "Script paused";
        } else if (session_->mode() == PlayMode::Play) {
            modeColor = session_->paused() ? theme::kWarning : theme::kSuccess;
            modeLabel = session_->paused() ? "Paused" : "Playing";
        } else if (session_->mode() == PlayMode::Run) {
            modeColor = session_->paused() ? theme::kWarning : theme::kInfo;
            modeLabel = session_->paused() ? "Paused" : "Running";
        }
        const ImVec2 dot = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddCircleFilled({dot.x + 4.0f, dot.y + ImGui::GetTextLineHeight() * 0.5f}, 3.5f,
                                                    theme::u32(modeColor));
        ImGui::Dummy({10.0f, 1.0f});
        ImGui::SameLine();
        ImGui::TextUnformatted(modeLabel);
        ImGui::SameLine(0.0f, 24.0f);

        std::size_t unsavedScripts = 0;
        for (const auto &document : session_->documents())
            unsavedScripts += document->dirty() ? 1 : 0;
        ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicDim));
        ImGui::Text("%s%s", session_->sceneDirty() ? "Scene unsaved" : "Scene saved",
                    unsavedScripts ? (", " + std::to_string(unsavedScripts) + " unsaved script" +
                                      (unsavedScripts == 1 ? "" : "s")).c_str() : "");
        ImGui::SameLine(0.0f, 24.0f);
        const std::string &lastError = log_.lastError();
        if (!lastError.empty()) {
            ui::icon(Icon::Error, theme::kError);
            ImGui::SameLine();
            ImGui::TextUnformatted(lastError.substr(0, 120).c_str());
        } else {
            ImGui::TextUnformatted("No errors");
        }
        const std::string right = "York 0.1  |  " + std::to_string(static_cast<int>(viewport_.fps)) + " fps";
        ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::CalcTextSize(right.c_str()).x - 14.0f);
        ImGui::TextUnformatted(right.c_str());
        ImGui::PopStyleColor();
        ImGui::End();
    }

    // ---- home screen (D6) ---------------------------------------------------------

    void EditorApp::drawHome() {
        const ImGuiViewport *main = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(main->WorkPos);
        ImGui::SetNextWindowSize(main->WorkSize);
        ImGui::Begin("##Home", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
        const float columnWidth = std::min(720.0f, main->WorkSize.x - 64.0f);
        ImGui::SetCursorPos({(main->WorkSize.x - columnWidth) * 0.5f, main->WorkSize.y * 0.12f});
        ImGui::BeginGroup();
        ImGui::PushFont(nullptr, ImGui::GetFontSize() * 2.0f);
        ImGui::TextUnformatted("YorkEditor");
        ImGui::PopFont();
        ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicDim));
        ImGui::TextUnformatted("Open a project or start a new one.");
        ImGui::PopStyleColor();
        ImGui::Dummy({1.0f, 12.0f});

        if (ui::ribbonButton({.id = "home.new", .icon = Icon::Plus, .label = "New Project",
                              .tooltipTitle = "New Project", .tooltipBody = "Create a project folder with src/main.luau."}))
            commands_.run("file.newProject");
        ImGui::SameLine(0.0f, 8.0f);
        if (ui::ribbonButton({.id = "home.open", .icon = Icon::Folder, .label = "Open Project",
                              .tooltipTitle = "Open Project", .tooltipBody = "Open a .yorkproj file."}))
            commands_.run("file.openProject");
        ImGui::Dummy({1.0f, 18.0f});

        ui::sectionLabel("Recent projects");
        ImGui::Separator();
        if (config_.recentProjects.empty())
            ImGui::TextDisabled("No recent projects yet.");
        std::optional<fs::path> open;
        std::optional<fs::path> forget;
        for (const fs::path &recent : config_.recentProjects) {
            std::error_code error;
            const bool exists = fs::is_regular_file(recent, error);
            ImGui::PushID(recent.string().c_str());
            ui::icon(exists ? Icon::Folder : Icon::Warning, exists ? theme::kAccent : theme::kWarning);
            ImGui::SameLine();
            const std::string label = recent.parent_path().filename().string();
            if (ImGui::Selectable(label.c_str(), false, ImGuiSelectableFlags_AllowDoubleClick, {columnWidth * 0.4f, 0.0f}) &&
                exists)
                open = recent;
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicFaint));
            ImGui::TextUnformatted(exists ? recent.parent_path().string().c_str() : "Missing; remove from the list?");
            ImGui::PopStyleColor();
            if (!exists) {
                ImGui::SameLine();
                if (ImGui::SmallButton("Remove"))
                    forget = recent;
            }
            ImGui::PopID();
        }
        ImGui::Dummy({1.0f, 18.0f});
        ui::sectionLabel("Getting started");
        ImGui::Separator();
        ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicDim));
        ImGui::TextWrapped("A project is a folder with a .yorkproj manifest, Luau in src/, scenes in scenes/ and "
                           "source assets in assets/source. main.luau runs when you press Play; Run simulates "
                           "physics without scripts. Scenes are optional: a pure-Luau project builds its World on Play.");
        ImGui::PopStyleColor();
        ImGui::Dummy({1.0f, 10.0f});
        if (ui::ribbonButton({.id = "home.docs", .icon = Icon::Info, .label = "Documentation",
                              .tooltipTitle = "Documentation",
                              .tooltipBody = "Guides, tutorials, examples, and the Luau API reference."}))
            openDocumentationTopic("welcome");
        ImGui::SameLine(0.0f, 8.0f);
        if (ui::ribbonButton({.id = "home.luau", .icon = Icon::Script, .label = "Luau API",
                              .tooltipTitle = "Luau API reference",
                              .tooltipBody = "Every class, member, global, enum, and type exposed to Luau."})) {
            showDocumentation();
            documentationState_.openOverview();
        }
        ImGui::SameLine(0.0f, 8.0f);
        if (ui::ribbonButton({.id = "home.tutorial", .icon = Icon::File, .label = "First Project",
                              .tooltipTitle = "Tutorial: your first project",
                              .tooltipBody = "From an empty folder to a moving part and a built game."}))
            openDocumentationTopic("first-project");
        ImGui::EndGroup();
        ImGui::End();

        if (forget) {
            std::erase(config_.recentProjects, *forget);
            config_.save(configDirectory_);
        }
        if (open)
            openProject(*open);
    }

    // ---- dialogs -------------------------------------------------------------------

    void EditorApp::drawDialogs() {
        const auto center = [] {
            ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, {0.5f, 0.5f});
        };

        if (std::exchange(openUnsavedDialog_, false)) ImGui::OpenPopup("Unsaved changes");
        center();
        if (ImGui::BeginPopupModal("Unsaved changes", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Save your changes before %s?", pendingWhat_.c_str());
            if (session_) {
                if (session_->sceneDirty())
                    ImGui::BulletText("Scene: %s", session_->sceneTitle().c_str());
                for (const auto &document : session_->documents())
                    if (document->dirty())
                        ImGui::BulletText("Script: %s", document->title.c_str());
            }
            ImGui::Dummy({1.0f, 6.0f});
            if (ImGui::Button("Save")) {
                const bool needsName = session_ && session_->sceneDirty() && !session_->sceneFile();
                if (needsName) {
                    nameInput_ = "Main";
                    openSaveSceneDialog_ = true;
                } else if (!session_ || session_->saveAll()) {
                    if (pendingAfterSave_) std::exchange(pendingAfterSave_, nullptr)();
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Don't Save")) {
                if (pendingAfterSave_) std::exchange(pendingAfterSave_, nullptr)();
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) {
                pendingAfterSave_ = nullptr;
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        if (std::exchange(openSaveSceneDialog_, false)) ImGui::OpenPopup("Save Scene");
        center();
        if (ImGui::BeginPopupModal("Save Scene", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("Scene name (saved as scenes/<name>.yorkscene):");
            if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
            const bool enter = ui::inputText("##sceneName", nameInput_, ImGuiInputTextFlags_EnterReturnsTrue);
            if ((ImGui::Button("Save") || enter) && session_) {
                if (session_->saveSceneAs(nameInput_)) {
                    session_->saveAll();
                    if (pendingAfterSave_) std::exchange(pendingAfterSave_, nullptr)();
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) {
                pendingAfterSave_ = nullptr;
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        if (std::exchange(openNewProjectDialog_, false)) ImGui::OpenPopup("New Project");
        center();
        if (ImGui::BeginPopupModal("New Project", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("Name");
            ui::inputText("##projectName", nameInput_);
            ImGui::TextUnformatted("Location");
            ImGui::TextDisabled("%s", newProjectLocation_.string().c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("Change...")) {
                std::string error;
                if (auto chosen = chooseFolder(newProjectLocation_, &error))
                    newProjectLocation_ = *chosen;
                if (!error.empty()) log_.error(LogSource::Editor, error);
            }
            ImGui::TextDisabled("Creates %s", (newProjectLocation_ / nameInput_).string().c_str());
            if (ImGui::Button("Create") && !nameInput_.empty()) {
                try {
                    const auto project = engine::ProjectManager::create(newProjectLocation_ / nameInput_, nameInput_);
                    openProject(project.manifest);
                } catch (const std::exception &error) {
                    log_.error(LogSource::Editor, std::string{"Cannot create the project: "} + error.what());
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel"))
                ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }

        if (std::exchange(openNewScriptDialog_, false)) ImGui::OpenPopup("New Script");
        center();
        if (ImGui::BeginPopupModal("New Script", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("Path below src/ (require(\"<path>\") loads it):");
            if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
            const bool enter = ui::inputText("##scriptName", nameInput_, ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::TextUnformatted("Runs in:");
            ImGui::SameLine();
            for (const auto &choice : {std::pair{engine::RunContext::Shared, "Shared"},
                                       std::pair{engine::RunContext::Server, "Server"},
                                       std::pair{engine::RunContext::Client, "Client"}}) {
                if (ImGui::RadioButton(choice.second, newScriptContext_ == choice.first))
                    newScriptContext_ = choice.first;
                ImGui::SameLine();
            }
            ImGui::NewLine();
            if ((ImGui::Button("Create") || enter) && session_) {
                session_->createScript(nameInput_, newScriptContext_);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel"))
                ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }

        if (std::exchange(openRecoveryDialog_, false)) ImGui::OpenPopup("Recover unsaved work");
        center();
        if (ImGui::BeginPopupModal("Recover unsaved work", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("YorkEditor closed with unsaved changes in this project.");
            ImGui::TextDisabled("Nothing is restored unless you choose to.");
            if (ImGui::Button("Restore") && session_) {
                session_->restoreRecovery();
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Keep Both") && session_) {
                session_->keepRecoveryAsCopies();
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Discard") && session_) {
                session_->discardRecovery();
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        if (std::exchange(openAboutDialog_, false)) ImGui::OpenPopup("About YorkEditor");
        center();
        if (ImGui::BeginPopupModal("About YorkEditor", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("YorkEditor 0.1");
            ImGui::TextDisabled("Dear ImGui %s, Luau analysis built in.", IMGUI_VERSION);
            if (ImGui::Button("Documentation")) {
                ImGui::CloseCurrentPopup();
                openDocumentationTopic("welcome");
            }
            ImGui::SameLine();
            if (ImGui::Button("Close"))
                ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
    }
}
