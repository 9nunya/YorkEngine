#include "editor/editor_session.hxx"

#include <algorithm>
#include <cmath>
#include <set>
#include <thread>
#include <stdexcept>
#include <utility>

#include <glm/gtc/constants.hpp>

#include "engine/core/world/world.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/core/positional_instance.hxx"
#include "engine/reflection/reflection.hxx"
#include "engine/render/camera_instance.hxx"
#include "engine/render/mesh_part_instance.hxx"
#include "engine/scene/scene_document.hxx"

namespace york::editor {
    namespace fs = std::filesystem;
    using engine::Instance;
    using engine::reflection::PropertyValue;
    using engine::reflection::Registry;

    // ---- edit camera ---------------------------------------------------------

    glm::quat EditCamera::rotation() const {
        return glm::angleAxis(yaw, glm::vec3{0.0f, 1.0f, 0.0f}) * glm::angleAxis(pitch, glm::vec3{1.0f, 0.0f, 0.0f});
    }

    glm::vec3 EditCamera::forward() const {
        return rotation() * glm::vec3{0.0f, 0.0f, -1.0f};
    }

    glm::vec3 EditCamera::right() const {
        return rotation() * glm::vec3{1.0f, 0.0f, 0.0f};
    }

    void EditCamera::apply() {
        if (!camera)
            camera = std::make_unique<engine::CameraInstance>("EditCamera");
        pitch = std::clamp(pitch, -glm::half_pi<float>() + 0.01f, glm::half_pi<float>() - 0.01f);
        camera->setLocalPFrame({.position = position, .rotation = rotation()});
    }

    // ---- session ---------------------------------------------------------------

    EditorSession::EditorSession(engine::Engine &engine, engine::Project project, EditorLog &log, EditorConfig &config)
        : engine_{engine}, project_{std::move(project)}, assets_{project_}, log_{log}, config_{config} {
        engine_.configureProject(project_.resolve("src"), project_.manifest.parent_path());
        engine_.setSceneProject(project_);
        engine_.setAssetLocator([this](std::string_view assetId) -> std::optional<fs::path> {
            try {
                const auto source = assets_.locate(assetId);
                if (!source)
                    return std::nullopt;
                return project_.resolve(*source);
            } catch (const std::exception &error) {
                log_.error(LogSource::Assets, std::string{"asset lookup failed: "} + error.what());
                return std::nullopt;
            }
        });
        engine_.setPrintHandler([this](std::string_view line) { log_.info(LogSource::Script, std::string{line}); });
        engine_.setDiagnosticHandler([this](std::string_view line) { log_.error(LogSource::Script, std::string{line}); });
        camera.apply();

        if (const auto definitions = LuauLanguageService::loadDefinitions()) {
            language_ = std::make_unique<LuauLanguageService>(project_.manifest.parent_path(), *definitions);
            language_->setAssetProvider([this] {
                const auto now = std::chrono::steady_clock::now();
                if (now >= nextAssetCompletionScan_) {
                    completionAssets_ = assets_.scan();
                    nextAssetCompletionScan_ = now + std::chrono::seconds{1};
                }
                return completionAssets_;
            });
            if (!language_->definitionsLoaded())
                log_.warning(LogSource::Editor, "Script analysis without York types: " + language_->definitionsError());
        } else {
            log_.warning(LogSource::Editor,
                         "YorkEngine.d.luau was not found, so scripts are edited without type checking. "
                         "Set YORK_LUAU_DEFINITIONS or keep the file beside york-editor.");
        }

        if (project_.startupScene) {
            openScene(project_.resolve(*project_.startupScene));
        } else {
            log_.info(LogSource::Editor, "Opened " + project_.name + " (no scenes yet; main.luau builds the World on Play)");
        }
        config_.touchRecent(project_.manifest);
    }

    EditorSession::~EditorSession() {
        engine_.scripting().setDebugHost(nullptr);
        engine_.setPrintHandler({});
        engine_.setDiagnosticHandler({});
        engine_.setAssetLocator({});
        engine_.setGameInputSuspended(false, false);
    }

    std::string EditorSession::sceneTitle() const {
        return sceneFile_ ? sceneFile_->stem().string() : std::string{"Untitled scene"};
    }

    bool EditorSession::anythingDirty() const {
        if (sceneDirty())
            return true;
        return std::any_of(documents_.begin(), documents_.end(),
                           [](const auto &document) { return document->dirty(); });
    }

    // ---- snapshots and undo ----------------------------------------------------

    std::shared_ptr<const std::string> EditorSession::snapshot() {
        return std::make_shared<const std::string>(engine::scene::serialize(
            engine_.world(), engine_.propertyContext(),
            [this](const Instance &instance) { return engine_.isEngineOwned(instance); }));
    }

    void EditorSession::restore(const std::string &text) {
        const auto context = engine_.propertyContext();
        auto parsed = engine::scene::parse(text, context);
        engine::scene::replaceWorldContent(engine_.world(), std::move(parsed), context,
                                           [this](const Instance &instance) { return engine_.isEngineOwned(instance); });
        selection_.clear();
    }

    std::vector<InstancePath> EditorSession::selectionPaths() const {
        std::vector<InstancePath> paths;
        for (const Instance *instance : selection_)
            paths.push_back(pathOf(*instance));
        return paths;
    }

    void EditorSession::restoreSelection(const std::vector<InstancePath> &paths) {
        selection_.clear();
        for (const InstancePath &path : paths)
            if (Instance *instance = resolvePath(engine_.world(), path); instance && instance != &engine_.world())
                selection_.push_back(instance);
    }

    void EditorSession::pushSnapshotAction(std::string label, std::shared_ptr<const std::string> before,
                                           std::vector<InstancePath> selectionBefore) {
        auto after = snapshot();
        if (*after == *before)
            return; // nothing actually changed
        std::vector<InstancePath> selectionAfter = selectionPaths();
        undo_.push({
            .label = std::move(label),
            .undo = [this, before, selectionBefore] {
                restore(*before);
                restoreSelection(selectionBefore);
            },
            .redo = [this, after, selectionAfter] {
                restore(*after);
                restoreSelection(selectionAfter);
            },
        });
    }

    void EditorSession::recordEdit(const std::string &label, const std::function<void()> &mutate) {
        // Play-time edits are allowed but never recorded: Stop throws the
        // played World away, exactly as in Studio.
        if (mode_ != PlayMode::Edit) {
            mutate();
            return;
        }
        auto before = snapshot();
        auto selectionBefore = selectionPaths();
        try {
            mutate();
        } catch (const std::exception &error) {
            log_.error(LogSource::Editor, label + " failed: " + error.what());
            restore(*before);
            restoreSelection(selectionBefore);
            return;
        }
        pushSnapshotAction(label, std::move(before), std::move(selectionBefore));
    }

    // ---- scene documents ---------------------------------------------------------

    void EditorSession::newScene() {
        if (mode_ != PlayMode::Edit)
            stop();
        engine_.clearWorld();
        selection_.clear();
        sceneFile_.reset();
        undo_.clear();
        log_.info(LogSource::Editor, "New scene");
    }

    bool EditorSession::openScene(const fs::path &file) {
        if (mode_ != PlayMode::Edit)
            stop();
        try {
            for (const std::string &warning : engine_.loadScene(file))
                log_.warning(LogSource::Editor, file.filename().string() + ": " + warning);
        } catch (const std::exception &error) {
            log_.error(LogSource::Editor, "Cannot open " + file.filename().string() + ": " + error.what());
            return false;
        }
        selection_.clear();
        sceneFile_ = file;
        undo_.clear();
        log_.info(LogSource::Editor, "Opened scene " + file.filename().string());
        return true;
    }

    bool EditorSession::saveScene() {
        if (!sceneFile_)
            return false;
        // During a test run the authored scene is the pre-play snapshot.
        const std::string text = mode_ == PlayMode::Edit ? *snapshot() : playSnapshot_;
        try {
            engine::scene::writeFileAtomically(*sceneFile_, text);
        } catch (const std::exception &error) {
            log_.error(LogSource::Editor, std::string{"Save failed: "} + error.what());
            return false;
        }
        if (mode_ == PlayMode::Edit)
            undo_.markSaved();
        log_.info(LogSource::Editor, "Saved " + sceneFile_->filename().string());
        return true;
    }

    bool EditorSession::saveSceneAs(const std::string &name) {
        std::string clean;
        for (const char c : name)
            if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == ' ')
                clean += c;
        if (clean.empty()) {
            log_.error(LogSource::Editor, "Scene names use letters, digits, spaces, - and _.");
            return false;
        }
        sceneFile_ = project_.resolve("scenes") / (clean + std::string{engine::scene::kExtension});
        return saveScene();
    }

    bool EditorSession::saveAll() {
        bool ok = true;
        if (sceneFile_ && sceneDirty())
            ok = saveScene() && ok;
        for (auto &document : documents_)
            if (document->dirty())
                ok = saveScript(*document) && ok;
        return ok;
    }

    void EditorSession::setStartupScene() {
        if (!sceneFile_) {
            log_.error(LogSource::Editor, "Save the scene before making it the startup scene.");
            return;
        }
        project_.startupScene = sceneFile_->lexically_relative(project_.manifest.parent_path());
        try {
            engine::ProjectManager::save(project_);
            log_.info(LogSource::Editor, "Startup scene is now " + project_.startupScene->generic_string());
        } catch (const std::exception &error) {
            log_.error(LogSource::Editor, std::string{"Cannot update the project: "} + error.what());
        }
    }

    // ---- selection -----------------------------------------------------------------

    void EditorSession::pruneSelection() {
        std::erase_if(selection_, [](const Instance *instance) {
            return instance == nullptr || instance->isDestroyed() || instance->isDestroying();
        });
    }

    Instance *EditorSession::primarySelection() const {
        for (Instance *instance : selection_)
            if (!instance->isDestroyed())
                return instance;
        return nullptr;
    }

    bool EditorSession::isSelected(const Instance &instance) const {
        return std::find(selection_.begin(), selection_.end(), &instance) != selection_.end();
    }

    void EditorSession::select(Instance *instance, const bool additive) {
        pruneSelection();
        if (instance == nullptr) {
            if (!additive) selection_.clear();
            return;
        }
        if (additive) {
            if (isSelected(*instance)) std::erase(selection_, instance);
            else selection_.push_back(instance);
        } else {
            selection_ = {instance};
        }
    }

    void EditorSession::selectOnly(std::vector<Instance *> instances) {
        selection_ = std::move(instances);
        pruneSelection();
    }

    void EditorSession::clearSelection() {
        selection_.clear();
    }

    void EditorSession::selectAll() {
        selection_.clear();
        for (Instance *child : engine_.world().children())
            if (!engine_.isEngineOwned(*child))
                selection_.push_back(child);
    }

    // ---- edits -------------------------------------------------------------------------

    Instance *EditorSession::defaultParent() const {
        return &engine_.world();
    }

    Instance *EditorSession::insert(const std::string_view className, Instance *parent,
                                    std::optional<glm::vec3> position) {
        Instance *created = nullptr;
        recordEdit("Insert " + std::string{className}, [&] {
            auto instance = Registry::instance().create(className);
            if (auto *positional = dynamic_cast<engine::PositionalInstance *>(instance.get())) {
                if (!position && (parent == nullptr || parent == &engine_.world())) {
                    // Where the camera looks, 10 m ahead, snapped and above ground.
                    glm::vec3 target = camera.position + camera.forward() * 10.0f;
                    if (config_.moveSnapEnabled && config_.moveSnap > 0.0f)
                        target = glm::round(target / config_.moveSnap) * config_.moveSnap;
                    target.y = std::max(target.y, 0.5f);
                    position = target;
                }
                if (position)
                    positional->setPosition(*position);
            }
            Instance &target = parent != nullptr ? *parent : *defaultParent();
            created = &target.addChild(std::move(instance));
            selection_ = {created};
        });
        return created;
    }

    Instance *EditorSession::insertMeshAsset(const std::string &assetId, const glm::vec3 position) {
        const std::size_t meshes = engine_.meshCountForAsset(assetId);
        if (meshes == 0) {
            log_.error(LogSource::Assets, "Asset " + assetId + " has no meshes the editor can load.");
            return nullptr;
        }
        const auto asset = assets_.find(assetId);
        const std::string name = asset ? asset->source.stem().string() : std::string{"MeshPart"};
        Instance *created = nullptr;
        recordEdit("Insert " + name, [&] {
            const auto context = engine_.propertyContext();
            const auto makePart = [&](const std::string &key, const std::string &partName) {
                auto part = Registry::instance().create("MeshPart");
                part->setName(partName);
                Registry::instance().property(*part, "MeshAsset")->set(*part, key, context);
                return part;
            };
            if (meshes == 1) {
                auto part = makePart(assetId, name);
                static_cast<engine::PositionalInstance &>(*part).setPosition(position);
                created = &engine_.world().addChild(std::move(part));
            } else {
                // A multi-mesh file becomes a folder of MeshParts ("id#n").
                auto model = Registry::instance().create("Instance");
                model->setName(name);
                Instance &folder = engine_.world().addChild(std::move(model));
                for (std::size_t i = 0; i < meshes; ++i) {
                    auto part = makePart(assetId + "#" + std::to_string(i), name + std::to_string(i + 1));
                    static_cast<engine::PositionalInstance &>(*part).setPosition(position);
                    folder.addChild(std::move(part));
                }
                created = &folder;
            }
            selection_ = {created};
        });
        return created;
    }

    namespace {
        // Selected instances whose ancestors are not also selected, so a
        // subtree is handled once.
        [[nodiscard]] std::vector<Instance *> topLevel(const std::vector<Instance *> &selection,
                                                       const engine::Engine &engine) {
            std::vector<Instance *> roots;
            const std::set<Instance *> chosen(selection.begin(), selection.end());
            for (Instance *instance : selection) {
                if (instance->isDestroyed() || engine.isEngineOwned(*instance))
                    continue;
                bool nested = false;
                for (Instance *ancestor = instance->parent(); ancestor != nullptr; ancestor = ancestor->parent())
                    nested = nested || chosen.contains(ancestor);
                if (!nested)
                    roots.push_back(instance);
            }
            return roots;
        }
    }

    void EditorSession::deleteSelection() {
        const auto roots = topLevel(selection_, engine_);
        if (roots.empty())
            return;
        recordEdit(roots.size() == 1 ? "Delete " + roots.front()->name() : "Delete " + std::to_string(roots.size()) + " items",
                   [&] {
            for (Instance *root : roots)
                root->destroy();
            selection_.clear();
        });
    }

    void EditorSession::duplicateSelection() {
        const auto roots = topLevel(selection_, engine_);
        if (roots.empty())
            return;
        recordEdit("Duplicate", [&] {
            std::vector<Instance *> created;
            for (Instance *root : roots) {
                const Instance *only[]{root};
                auto parsed = engine::scene::parse(engine::scene::serializeInstances(only, engine_.propertyContext()),
                                                   engine_.propertyContext());
                Instance *parent = root->parent();
                const std::size_t index = parent->childIndex(*root) + 1;
                Instance &copy = parent->addChild(std::move(parsed.roots.front()));
                parent->moveChild(copy, index);
                created.push_back(&copy);
            }
            selection_ = created;
        });
    }

    void EditorSession::copySelection() {
        const auto roots = topLevel(selection_, engine_);
        if (roots.empty())
            return;
        std::vector<const Instance *> constRoots(roots.begin(), roots.end());
        clipboard_ = engine::scene::serializeInstances(constRoots, engine_.propertyContext());
    }

    void EditorSession::paste() {
        if (clipboard_.empty())
            return;
        recordEdit("Paste", [&] {
            auto parsed = engine::scene::parse(clipboard_, engine_.propertyContext());
            Instance *primary = primarySelection();
            Instance &parent = primary != nullptr && primary->parent() != nullptr ? *primary->parent() : *defaultParent();
            std::vector<Instance *> created;
            for (auto &root : parsed.roots)
                created.push_back(&parent.addChild(std::move(root)));
            selection_ = created;
        });
    }

    void EditorSession::groupSelection() {
        const auto roots = topLevel(selection_, engine_);
        if (roots.empty())
            return;
        recordEdit("Group", [&] {
            Instance &parent = roots.front()->parent() != nullptr ? *roots.front()->parent() : *defaultParent();
            const std::size_t index = parent.childIndex(*roots.front());
            auto folder = Registry::instance().create("Instance");
            folder->setName("Model");
            Instance &group = parent.addChild(std::move(folder));
            parent.moveChild(group, index);
            for (Instance *root : roots)
                group.reparentChild(*root);
            selection_ = {&group};
        });
    }

    void EditorSession::ungroupSelection() {
        std::vector<Instance *> groups;
        for (Instance *instance : topLevel(selection_, engine_))
            if (Registry::instance().className(*instance) == "Instance" && instance->parent() != nullptr)
                groups.push_back(instance);
        if (groups.empty())
            return;
        recordEdit("Ungroup", [&] {
            std::vector<Instance *> released;
            for (Instance *group : groups) {
                Instance &parent = *group->parent();
                for (Instance *child : group->children()) {
                    parent.reparentChild(*child);
                    released.push_back(child);
                }
                group->destroy();
            }
            selection_ = released;
        });
    }

    void EditorSession::rename(Instance &instance, const std::string &name) {
        if (name.empty() || name == instance.name())
            return;
        recordEdit("Rename to " + name, [&] { instance.setName(name); });
    }

    void EditorSession::reparent(const std::vector<Instance *> &instances, Instance &parent,
                                 const std::optional<std::size_t> index) {
        std::vector<Instance *> movable;
        for (Instance *instance : topLevel(instances, engine_)) {
            bool cycle = instance == &parent;
            for (const Instance *ancestor = &parent; ancestor != nullptr && !cycle; ancestor = ancestor->parent())
                cycle = ancestor == instance;
            if (!cycle)
                movable.push_back(instance);
        }
        if (movable.empty())
            return;
        recordEdit(movable.size() == 1 ? "Move " + movable.front()->name() : "Move items", [&] {
            std::size_t at = index.value_or(parent.children().size());
            for (Instance *instance : movable) {
                if (instance->parent() == &parent && parent.childIndex(*instance) < at)
                    --at; // removing it shifts the target slot left
                if (instance->parent() != &parent)
                    parent.reparentChild(*instance);
                parent.moveChild(*instance, at++);
            }
            selection_ = movable;
        });
    }

    void EditorSession::applyLive(Instance &instance, const std::string_view property, const PropertyValue &value) {
        const auto *info = Registry::instance().property(instance, property);
        if (info == nullptr || info->readOnly())
            return;
        try {
            info->set(instance, value, engine_.propertyContext());
        } catch (const std::invalid_argument &) {
            // Mid-drag values outside the valid range are simply not applied.
        }
    }

    void EditorSession::setProperty(Instance &instance, const std::string_view property,
                                    const PropertyValue &value, const PropertyValue &before) {
        const auto *info = Registry::instance().property(instance, property);
        if (info == nullptr || info->readOnly())
            return;
        const auto context = engine_.propertyContext();
        if (mode_ != PlayMode::Edit) {
            try {
                info->set(instance, value, context);
            } catch (const std::invalid_argument &error) {
                log_.error(LogSource::Editor, std::string{property} + ": " + error.what());
            }
            return;
        }
        // The widget may have applied live values already; rewind to the
        // starting value so the step's "before" is the real before.
        try {
            info->set(instance, before, context);
        } catch (const std::invalid_argument &) {
        }
        auto beforeSnapshot = snapshot();
        auto selectionBefore = selectionPaths();
        try {
            info->set(instance, value, context);
        } catch (const std::invalid_argument &error) {
            log_.error(LogSource::Editor, std::string{property} + ": " + error.what());
            return;
        }
        pushSnapshotAction("Set " + std::string{property}, std::move(beforeSnapshot), std::move(selectionBefore));
    }

    void EditorSession::beginTransform() {
        if (mode_ != PlayMode::Edit)
            return;
        transformBefore_ = snapshot();
        transformSelection_ = selectionPaths();
    }

    void EditorSession::commitTransform(const std::string &label) {
        if (!transformBefore_)
            return;
        pushSnapshotAction(label, std::move(transformBefore_), std::move(transformSelection_));
        transformBefore_.reset();
        transformSelection_.clear();
    }

    // ---- play-test ---------------------------------------------------------------------

    void EditorSession::play() {
        if (mode_ != PlayMode::Edit)
            return;
        autosaveTick(0.0, true);
        playSnapshot_ = *snapshot();
        selectionBeforePlay_ = selectionPaths();
        engine_.resetScripting();
        applyBreakpoints();
        // Play like the shipped game: physics solved on worker threads, and a
        // frame never spends more than ~8 ms catching the simulation up.
        {
            auto settings = engine_.simulation().settings();
            settings.workerCount = std::clamp(std::thread::hardware_concurrency(), 1u, 4u);
            settings.frameBudgetSeconds = 1.0f / 120.0f;
            engine_.simulation().setSettings(settings);
        }
        mode_ = PlayMode::Play;
        paused_ = false;
        stopRequested_ = false;
        log_.info(LogSource::Editor, "Play");
        const fs::path entry = project_.resolve(project_.entryScript);
        try {
            const std::string source = engine::ProjectManager::readEntryScript(project_);
            const std::string error = engine_.scripting().execute(source, sourceName(entry));
            if (!error.empty())
                log_.error(LogSource::Script, error);
        } catch (const std::exception &error) {
            log_.error(LogSource::Script, error.what());
        }
        if (stopRequested_)
            stop();
    }

    void EditorSession::run() {
        if (mode_ != PlayMode::Edit)
            return;
        autosaveTick(0.0, true);
        playSnapshot_ = *snapshot();
        selectionBeforePlay_ = selectionPaths();
        // A fresh VM with nothing executed: York has no server scripts yet,
        // so Run is physics only (D14).
        engine_.resetScripting();
        mode_ = PlayMode::Run;
        paused_ = false;
        log_.info(LogSource::Editor, "Run (physics only, no scripts)");
    }

    void EditorSession::togglePause() {
        if (mode_ == PlayMode::Edit)
            return;
        paused_ = !paused_;
        log_.info(LogSource::Editor, paused_ ? "Paused" : "Resumed");
    }

    void EditorSession::stop() {
        if (mode_ == PlayMode::Edit)
            return;
        if (scriptPause_) {
            // Inside the script's own call stack: let it unwind first, the
            // real stop happens when step() regains control.
            stopRequested_ = true;
            resume_ = engine::LuauResume::Continue;
            return;
        }
        engine_.resetScripting();
        engine_.setGameInputSuspended(false, false);
        try {
            restore(playSnapshot_);
        } catch (const std::exception &error) {
            log_.error(LogSource::Editor, std::string{"Cannot restore the pre-play scene: "} + error.what());
        }
        restoreSelection(selectionBeforePlay_);
        playSnapshot_.clear();
        mode_ = PlayMode::Edit;
        paused_ = false;
        stopRequested_ = false;
        log_.info(LogSource::Editor, "Stopped; scene restored");
    }

    void EditorSession::step(const float deltaSeconds, const bool viewportOwnsKeyboard, const bool viewportOwnsMouse) {
        pruneSelection();
        if (std::exchange(playRequested_, false) && mode_ == PlayMode::Edit)
            play();
        const float dt = std::clamp(deltaSeconds, 0.0f, 0.1f);
        const std::size_t sceneRevision = engine_.sceneRevision();
        switch (mode_) {
            case PlayMode::Edit:
                engine_.setGameInputSuspended(true, true);
                engine_.step(dt, {.updateInput = false, .simulate = false, .runScripts = false});
                break;
            case PlayMode::Play:
                // The game hears the keyboard while the viewport has focus
                // and the mouse while it is over the scene (D4).
                engine_.setGameInputSuspended(!viewportOwnsKeyboard, !viewportOwnsMouse);
                engine_.step(dt, {.updateInput = !paused_, .simulate = !paused_, .runScripts = !paused_});
                break;
            case PlayMode::Run:
                engine_.setGameInputSuspended(true, true);
                engine_.step(dt, {.updateInput = false, .simulate = !paused_, .runScripts = false});
                break;
        }
        if (engine_.sceneRevision() != sceneRevision)
            selection_.clear();
        if (stopRequested_)
            stop();
    }

    const engine::CameraInstance *EditorSession::renderCamera() {
        camera.apply();
        return mode_ == PlayMode::Play ? nullptr : camera.camera.get();
    }
}
