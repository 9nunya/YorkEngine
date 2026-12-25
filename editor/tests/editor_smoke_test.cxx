#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <GLFW/glfw3.h>

#include "editor/editor_app.hxx"
#include "engine/core/world/world.hxx"
#include "engine/project/project.hxx"
#include "engine/reflection/reflection.hxx"
#include "engine/render/mesh_part_instance.hxx"
#include "engine/render/landscape_instances.hxx"
#include "engine/render/part_instance.hxx"

namespace {
    namespace fs = std::filesystem;
    using namespace york;
    using editor::EditorApp;
    using editor::PlayMode;

    constexpr int kSkip = 77;

    std::vector<std::string> failures;

    void expect(const bool condition, const std::string &message) {
        if (!condition) {
            failures.push_back(message);
            std::cerr << "FAIL: " << message << '\n';
        }
    }

    engine::Instance *findChild(engine::Instance &parent, const std::string &name) {
        for (engine::Instance *child : parent.children())
            if (child->name() == name)
                return child;
        return nullptr;
    }

    bool logContains(EditorApp &app, const std::string &text) {
        for (const auto &entry : app.log().entries())
            if (entry.message.find(text) != std::string::npos)
                return true;
        return false;
    }

    void write(const fs::path &path, const std::string &text) {
        std::ofstream file{path, std::ios::binary};
        file << text;
    }
}

// Drives the real editor, hidden, through E0-E3 flows: insert and edit with
// undo/redo, save, Play with scripts and Stop restoring the scene, Run,
// a breakpoint pausing in main.luau with evaluation in the paused frame,
// crash recovery, Build and Close Project. Every frame draws every panel,
// so UI code paths run for real too.
int main() {
    if (!glfwInit()) {
        std::cerr << "skipping: no display\n";
        return kSkip;
    }
    const fs::path root = fs::temp_directory_path() / "york-editor-smoke";
    fs::remove_all(root);
    fs::create_directories(root);
    const auto project = engine::ProjectManager::create(root / "Smoke", "Smoke");
    write(project.resolve(project.entryScript),
          "print(\"hello from play\")\n"
          "local p = Instance.new(\"Part\")\n"
          "p.Name = \"Spawned\"\n"
          "p.Parent = game.World\n");

    int pausesSeen = 0;
    std::string evaluated;
    bool done = false;
    // Second half: the same breakpoint flow through UI commands, run inside
    // the ImGui frame exactly like a ribbon click (the softlock regression).
    bool uiPhase = false;
    int uiPauses = 0;
    std::string uiEvaluated;
    std::string imageAssetId;
    std::string fontAssetId;

    editor::AppOptions options;
    options.project = project.manifest;
    options.hidden = true;
    options.frameLimit = 400;
    options.driver = [&](EditorApp &app, const int frame) {
        editor::EditorSession *session = app.session();
        // Inside a paused script (nested frames): inspect, then continue.
        if (session && session->scriptPause() && !uiPhase) {
            ++pausesSeen;
            const auto &pause = *session->scriptPause();
            expect(!pause.frames.empty() && pause.frames.front().source == "main.luau" &&
                   pause.frames.front().line == 3, "breakpoint should pause at main.luau:3");
            evaluated = session->evaluate("p.Name .. \"!\"");
            session->resumeScript(engine::LuauResume::Continue);
            return;
        }
        if (!done && frame == 62) {
            expect(session == nullptr, "home screen between projects");
            expect(app.openProject(project.manifest), "reopen the project");
            return;
        }
        if (done || session == nullptr)
            return;
        auto &world = app.engine().world();
        switch (frame) {
            case 3: {
                const ImFont *font = ImGui::GetIO().FontDefault;
                expect(font != nullptr && std::string{font->GetDebugName()}.find("Plex") != std::string::npos,
                       "the editor UI uses IBM Plex Sans");
                engine::Instance *part = session->insert("Part");
                expect(part != nullptr && session->selection().size() == 1, "insert selects the new Part");
                session->beginTransform();
                session->applyLive(*part, "Position", glm::vec3{1.0f, 2.0f, 3.0f});
                session->commitTransform("Move");
                expect(session->undo().canUndo() && session->sceneDirty(), "edits are undoable and dirty the scene");
                session->undo().undo();
                auto *again = dynamic_cast<engine::Part *>(findChild(world, "Part"));
                expect(again && again->localPFrame().position != glm::vec3{1.0f, 2.0f, 3.0f}, "undo reverts the move");
                session->undo().undo();
                expect(findChild(world, "Part") == nullptr, "undo removes the inserted Part");
                session->undo().redo();
                session->undo().redo();
                again = dynamic_cast<engine::Part *>(findChild(world, "Part"));
                expect(again && again->localPFrame().position == glm::vec3{1.0f, 2.0f, 3.0f}, "redo restores insert and move");
                session->duplicateSelection();
                expect(world.children().size() >= 4, "duplicate adds a sibling");
                session->undo().undo();
                break;
            }
            case 6:
                expect(session->saveSceneAs("Main"), "save scene as Main");
                expect(fs::is_regular_file(project.resolve("scenes/Main.yorkscene")), "scene file written");
                expect(!session->sceneDirty(), "saved scene is clean");
                session->setStartupScene();
                session->newScene();
                if (auto *next = session->insert("Part")) session->rename(*next, "NextPart");
                expect(session->saveSceneAs("Next"), "save a second scene");
                expect(session->openScene(project.resolve("scenes/Main.yorkscene")), "reopen Main for editing");
                break;
            case 9: {
                session->play();
                expect(session->mode() == PlayMode::Play, "play enters Play");
                expect(logContains(app, "hello from play"), "print() reaches the Output log");
                expect(findChild(world, "Spawned") != nullptr, "main.luau ran in the live World");
                session->select(findChild(world, "Part"));
                expect(app.engine().scripting().execute(
                    "local scenes = game:GetService('SceneService')\n"
                    "assert(not pcall(function() scenes:LoadScene('../Main') end))\n"
                    "assert(not pcall(function() scenes:LoadScene('Missing') end))\n"
                    "scenes:LoadScene('Next')\n"
                    "assert(game.World:FindFirstChild('Part') ~= nil)\n", "transition.luau").empty(),
                    "script queues a valid scene and rejects invalid names");
                expect(findChild(world, "Part") != nullptr, "scene replacement is deferred");
                session->step(0.0f, false, false);
                expect(findChild(world, "NextPart") != nullptr && findChild(world, "Part") == nullptr,
                       "scene replacement loads the second scene");
                expect(session->selection().empty(), "scene replacement clears stale editor selection");
                std::ifstream nextFile{project.resolve("scenes/Next.yorkscene"), std::ios::binary};
                const std::string nextScene{std::istreambuf_iterator<char>{nextFile}, {}};
                nextFile.close();
                write(project.resolve("scenes/Next.yorkscene"), "not a scene");
                expect(app.engine().scripting().execute("game.SceneService:LoadScene('Next')", "badscene.luau").empty(),
                       "malformed scene request is queued");
                session->step(0.0f, false, false);
                expect(findChild(world, "NextPart") != nullptr && logContains(app, "cannot load scene Next"),
                       "malformed scene preserves the current world and reports an error");
                write(project.resolve("scenes/Next.yorkscene"), nextScene);
                break;
            }
            case 20:
                session->stop();
                expect(session->mode() == PlayMode::Edit, "stop returns to Edit");
                expect(findChild(world, "Spawned") == nullptr, "stop removes play-time Instances");
                expect(findChild(world, "Part") != nullptr, "stop keeps authored Instances");
                break;
            case 22: {
                auto *gui = session->insert("ScreenGui");
                auto *label = gui ? session->insert("TextLabel", gui) : nullptr;
                expect(gui && label, "insert menu can create a UI tree");
                if (label) {
                    session->setProperty(*label, "Position", glm::vec4{0.5f, 10.0f, 0.25f, 20.0f},
                                         glm::vec4{0.0f});
                    session->beginTransform();
                    session->applyLive(*label, "Text", std::string{"Hel"});
                    session->applyLive(*label, "Text", std::string{"Hello"});
                    session->commitTransform("Set Text");
                    auto *typed = dynamic_cast<engine::TextLabel *>(label);
                    expect(typed && typed->text() == "Hello" && typed->position().x.scale == 0.5f,
                           "UI properties are editable through reflection");
                    session->undo().undo();
                    auto *screenAfterUndo = findChild(world, "ScreenGui");
                    auto *labelAfterUndo = screenAfterUndo ?
                        dynamic_cast<engine::TextLabel *>(findChild(*screenAfterUndo, "TextLabel")) : nullptr;
                    expect(labelAfterUndo && labelAfterUndo->text().empty(), "UI property edit is undoable");
                    session->undo().redo();
                    expect(session->saveScene(), "save scene with UI");
                    expect(session->openScene(project.resolve("scenes/Main.yorkscene")), "reload scene with UI");
                    auto *screen = findChild(world, "ScreenGui");
                    auto *restored = screen ? dynamic_cast<engine::TextLabel *>(findChild(*screen, "TextLabel")) : nullptr;
                    expect(restored && restored->text() == "Hello", "UI survives scene save and reload");
                }
                break;
            }
            case 23: {
                auto *terrain = session->insert("Terrain");
                expect(terrain != nullptr, "terrain can be inserted for editing");
                if (terrain) {
                    session->beginTransform();
                    session->applyLive(*terrain, "Height", 42.0);
                    session->commitTransform("Set Height");
                    expect(static_cast<engine::TerrainInstance *>(terrain)->height() == 42.0f,
                           "terrain shape changes through the editor");
                    session->undo().undo();
                    auto *again = dynamic_cast<engine::TerrainInstance *>(findChild(world, "Terrain"));
                    expect(again && again->height() != 42.0f, "terrain edits can be undone");
                    session->undo().redo();
                    again = dynamic_cast<engine::TerrainInstance *>(findChild(world, "Terrain"));
                    expect(again && again->height() == 42.0f, "terrain edits can be redone");
                    if (again) {
                        const float original = again->heightAt(0, 0);
                        session->beginTransform();
                        expect(again->sculpt({0, 0}, 40.0f, 7.0f), "sculpt stroke changes terrain");
                        session->commitTransform("Sculpt terrain");
                        session->undo().undo();
                        auto *undone = dynamic_cast<engine::TerrainInstance *>(findChild(world, "Terrain"));
                        expect(undone && std::abs(undone->heightAt(0, 0) - original) < 1e-4f,
                               "sculpt stroke undo restores terrain");
                        session->undo().redo();
                        auto *redone = dynamic_cast<engine::TerrainInstance *>(findChild(world, "Terrain"));
                        expect(redone && std::abs(redone->heightAt(0, 0) - original - 7.0f) < 1e-4f,
                               "sculpt stroke redo restores terrain");
                        session->undo().undo();
                    }
                    session->undo().undo();
                    session->undo().undo();
                }
                break;
            }
            case 24:
                session->run();
                expect(session->mode() == PlayMode::Run, "run enters Run");
                expect(findChild(world, "Spawned") == nullptr, "Run executes no scripts");
                break;
            case 34:
                session->stop();
                break;
            case 38: {
                session->toggleBreakpoint(project.resolve(project.entryScript), 3);
                session->play();
                expect(pausesSeen == 1, "the breakpoint paused once");
                expect(evaluated == "\"Spawned!\"" || evaluated == "\"Part!\"",
                       "evaluate runs in the paused frame, got " + evaluated);
                session->stop();
                session->clearBreakpoints();
                break;
            }
            case 44: {
                editor::ScriptDocument *document = session->openScript(project.resolve(project.entryScript));
                expect(document != nullptr && !document->dirty(), "opening a script gives a clean buffer");
                if (document) {
                    document->editor.SetText("local broken: string = 5\n");
                    document->analysisPending = true;
                    document->lastEdit = -10.0;
                }
                break;
            }
            case 47: {
                // E2: register a model, place it, reimport it.
                const fs::path destination = project.resolve("assets/source");
                fs::create_directories(destination);
                fs::copy_file(fs::path{YORK_TEST_ASSETS} / "triangle.gltf", destination / "triangle.gltf",
                              fs::copy_options::overwrite_existing);
                try {
                    const auto record = session->assets().registerSource("assets/source/triangle.gltf");
                    fs::copy_file(fs::path{YORK_TEST_ASSETS} / "checker.png", destination / "checker.png",
                                  fs::copy_options::overwrite_existing);
                    imageAssetId = session->assets().registerSource("assets/source/checker.png").id;
                    const auto fontBytes = engine::ui::defaultFontData();
                    std::ofstream fontFile{destination / "font.ttf", std::ios::binary};
                    fontFile.write(reinterpret_cast<const char *>(fontBytes.data()),
                                   static_cast<std::streamsize>(fontBytes.size()));
                    fontFile.close();
                    const auto font = session->assets().registerSource("assets/source/font.ttf");
                    expect(font.type == "font", "TTF import is recognized as a font");
                    session->assets().inspect(font);
                    fontAssetId = font.id;
                    if (auto *document = session->openScript(project.resolve(project.entryScript))) {
                        const std::string original = document->editor.GetText();
                        document->editor.SetText("local part = Instance.new('MeshPart')\npart.MeshAsset = \"tri");
                        TextEditor::AutoCompleteState state{};
                        state.inString = true;
                        state.searchTerm = "tri";
                        state.searchTermStart = {1, 18};
                        state.searchTermEnd = {1, 21};
                        document->autocomplete.callback(state);
                        expect(state.suggestions.size() == 1 && state.suggestions.front() == record.id,
                               "editor completion inserts the imported mesh asset ID");
                        const std::string prefix = record.id.substr(0, 10);
                        const std::string line = "part.MeshAsset = \"" + prefix;
                        document->editor.SetText(line);
                        state.searchTerm = prefix.substr(9);
                        state.searchTermEnd = {0, line.size()};
                        document->autocomplete.callback(state);
                        expect(state.suggestions.size() == 1 && state.suggestions.front() == record.id.substr(9),
                               "completion preserves the earlier UUID segments");
                        const std::string unicode = "local s = 'é'; part.MeshAsset = \"tri";
                        document->editor.SetText(unicode);
                        state.searchTerm = "tri";
                        state.searchTermEnd = {0, unicode.size() - 1};
                        document->autocomplete.callback(state);
                        expect(state.suggestions.size() == 1 && state.suggestions.front() == record.id,
                               "completion handles UTF-8 before the asset string");
                        document->editor.SetText(original);
                    }
                    engine::Instance *placed = session->insertMeshAsset(record.id, {0.0f, 1.0f, 0.0f});
                    auto *part = dynamic_cast<engine::MeshPartInstance *>(placed);
                    expect(part != nullptr && part->meshAsset() == record.id && part->mesh().value != 0,
                           "a placed model resolves its mesh through the asset ID");
                    expect(app.engine().reloadMeshAsset(record.id) == 1, "reimport repoints the one MeshPart");
                } catch (const std::exception &error) {
                    expect(false, std::string{"asset registration failed: "} + error.what());
                }
                break;
            }
            case 50: {
                auto &documents = session->documents();
                expect(!documents.empty() && !documents.front()->diagnostics.empty(),
                       "the embedded language service reports the type error");
                session->insert("Part");
                session->autosaveTick(0.0, true);
                expect(session->hasRecovery(), "autosave writes a recovery copy");
                session->discardRecovery();
                expect(!session->hasRecovery(), "discard removes the recovery copy");
                if (!documents.empty()) session->closeScript(*documents.front());
                break;
            }
            case 54: {
                const fs::path output = root / "Built";
                expect(session->build(output), "build succeeds");
#if defined(__APPLE__)
                const fs::path app = output / "Smoke.app";
                const fs::path contents = app / "Contents";
                expect(fs::is_regular_file(contents / "MacOS" / "Smoke"), "build produces a native executable");
                expect(fs::is_regular_file(contents / "Resources" / "game.ypak"), "build writes the content pack");
                expect(fs::is_regular_file(contents / "Frameworks" / "libMoltenVK.dylib"), "build ships MoltenVK");
                expect(fs::is_regular_file(contents / "Info.plist"), "build writes Info.plist");
                // No source, metadata or GLSL anywhere in the built app.
                for (const auto &entry : fs::recursive_directory_iterator(app)) {
                    const std::string ext = entry.path().extension().string();
                    expect(ext != ".luau" && ext != ".yorkproj" && ext != ".yorkscene" &&
                           ext != ".vert" && ext != ".frag" && ext != ".gltf" && ext != ".obj",
                           "built app must contain no source/metadata: " + entry.path().filename().string());
                }
                // The pack bytes must not reveal script text or the project name.
                std::ifstream packFile{contents / "Resources" / "game.ypak", std::ios::binary};
                const std::string packBytes{std::istreambuf_iterator<char>{packFile}, {}};
                expect(packBytes.find("hello from play") == std::string::npos, "pack hides script text");
                expect(packBytes.find("Spawned") == std::string::npos, "pack hides string literals");
#endif
                // A Luau syntax error must fail the build before packaging.
                const fs::path broken = session->sourceRoot() / "broken.luau";
                write(broken, "local x = = 1\n");
                expect(!session->build(root / "BrokenBuild"), "a Luau error fails the build");
                fs::remove(broken);
                break;
            }
            case 58:
                app.closeProject();
                expect(app.session() == nullptr, "close project returns to the home screen");
                break;
            case 66:
                // The startup scene loads on open.
                expect(findChild(world, "Part") != nullptr, "the startup scene loads when the project opens");
                uiPhase = true;
                break;
            case 90:
                expect(uiPauses == 1, "the UI-started Play paused at the breakpoint once, got " + std::to_string(uiPauses));
                expect(uiEvaluated == "\"Spawned\"", "Debug Console evaluation while paused, got " + uiEvaluated);
                expect(session->mode() == PlayMode::Edit, "Stop from the UI ends the test");
                expect(findChild(world, "Spawned") == nullptr, "Stop from the UI restores the scene");
                done = true;
                app.requestQuit();
                break;
            default:
                break;
        }
    };

    options.uiDriver = [&](EditorApp &app, const int frame) {
        editor::EditorSession *session = app.session();
        if (!uiPhase || session == nullptr)
            return;
        if (session->scriptPause()) {
            // What the Debug Console does on Enter, then the Continue button.
            ++uiPauses;
            uiEvaluated = session->evaluate("p.Name");
            app.commands().run("debug.continue");
            return;
        }
        if (frame == 70) {
            session->toggleBreakpoint(project.resolve(project.entryScript), 4);
            expect(app.commands().run("test.play"), "the Play command runs");
            expect(session->mode() == PlayMode::Edit, "Play from the UI starts after the frame, not inside it");
        } else if (frame == 80) {
            expect(session->mode() == PlayMode::Play && !session->scriptPause(), "Continue resumed the game");
            expect(app.commands().run("test.stop"), "the Stop command runs");
        }
    };

    try {
        {
            EditorApp app{std::move(options)};
            app.run();
            expect(done, "the scripted run did not reach its end");
        }
#if defined(__APPLE__)
        // Exercise the actual built pack in a fresh runtime, not just editor Play.
        const auto loaded = engine::pack::GamePack::readFrom(root / "Built/Smoke.app/Contents/Resources/game.ypak");
        expect(loaded.has_value(), "built pack can be opened");
        if (loaded) {
            engine::Engine player{{.windowVisible = false}};
            player.setPack(std::make_shared<const engine::pack::GamePack>(*loaded));
            const std::string startup = player.startPackedGame();
            expect(startup.empty(), "packed game starts: " + startup);
            expect(!imageAssetId.empty() && loaded->contains(std::string{engine::pack::kImagePrefix} + imageAssetId),
                   "built pack contains the registered image");
            expect(!fontAssetId.empty() && loaded->contains(std::string{engine::pack::kFontPrefix} + fontAssetId),
                   "built pack contains the registered font");
            auto *ui = player.getService<engine::UiService>();
            expect(ui && ui->fonts().isKnown(fontAssetId), "packed runtime resolves the imported font");
            const std::string uiScript =
                "local gui = Instance.new('ScreenGui')\n"
                "local image = Instance.new('ImageLabel')\n"
                "image.Size = UDim2.fromOffset(64, 64)\n"
                "image.Image = '" + imageAssetId + "'\n"
                "image.Parent = gui\n"
                "gui.Parent = game.World\n";
            const std::string uiError = player.scripting().execute(uiScript, "image.luau");
            expect(uiError.empty(), "packed UI can reference the image: " + uiError);
            ui->setSurface({128.0f, 128.0f}, 1.0f);
            ui->layout();
            const auto &draw = ui->buildDrawData();
            expect(std::any_of(draw.uploads.begin(), draw.uploads.end(),
                               [](const auto &upload) { return upload.srgb && upload.width > 0 && upload.height > 0; }),
                   "packed UI decodes the image into a texture upload");
            expect(findChild(player.world(), "Part") != nullptr, "packed game loads the startup scene");
            const std::string request = player.scripting().execute("game.SceneService:LoadScene('Next')", "transition.luau");
            expect(request.empty(), "packed game queues a scene transition: " + request);
            player.step(0.0f);
            expect(findChild(player.world(), "NextPart") != nullptr && findChild(player.world(), "Part") == nullptr,
                   "packed game loads the second scene");
        }
#endif
    } catch (const std::exception &error) {
        std::cerr << "editor threw: " << error.what() << '\n';
        fs::remove_all(root);
        return 1;
    }
    fs::remove_all(root);
    if (!failures.empty()) {
        std::cerr << failures.size() << " check(s) failed\n";
        return 1;
    }
    std::cout << "editor smoke ok\n";
    return 0;
}
