#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include "engine/project/project.hxx"
#include "engine/project/asset_database.hxx"
#include "engine/core/world/world.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/scripting/luau_runtime.hxx"
#include "engine/render/part_instance.hxx"

namespace {
    namespace fs = std::filesystem;
    using york::engine::ProjectManager;

    void check(bool condition, const char *message) {
        if (!condition) throw std::runtime_error(message);
    }

    void write(const fs::path &path, const std::string &content) {
        std::ofstream file{path};
        file << content;
        if (!file) throw std::runtime_error("could not write test fixture: " + path.string());
    }

    struct Fixture {
        fs::path root;
        Fixture() {
            // Only remove the unique directory created by this test; do not
            // touch other tests' fixtures or files in the caller's build tree.
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            root = fs::current_path() / ("project-test-" + std::to_string(stamp));
            if (!fs::create_directory(root)) throw std::runtime_error("test fixture already exists");
            fs::create_directories(root / "project/src");
            fs::create_directories(root / "project/assets/source");
            write(root / "project/src/main.luau", "return 1\n");
            write(root / "outside.luau", "return 2\n");
        }
        ~Fixture() { std::error_code error; fs::remove_all(root, error); }
    };

    std::string manifest(const std::string &entry = "src/main.luau", int version = 1) {
        return "{\"schemaVersion\":" + std::to_string(version) +
            ",\"name\":\"Test Project\",\"engineVersion\":\"0.1.0\",\"entryScript\":\"" + entry +
            "\",\"startupScene\":null,\"assetRoots\":[\"assets/source\"],"
            "\"build\":{\"target\":\"host\",\"configuration\":\"debug\"}}";
    }

    void expectInvalid(const fs::path &path, const std::string &content, const char *fragment) {
        write(path, content);
        try {
            (void)ProjectManager::open(path);
        } catch (const std::runtime_error &error) {
            if (std::string{error.what()}.find(fragment) == std::string::npos)
                throw std::runtime_error(std::string{"unexpected diagnostic: "} + error.what());
            return;
        }
        throw std::runtime_error("invalid project was accepted");
    }
}

int main() {
    try {
        Fixture fixture;
        const auto path = fixture.root / "project/Test.yorkproj";
        write(path, manifest());
        const auto project = ProjectManager::open(path);
        check(project.name == "Test Project" && project.engineVersion == "0.1.0" &&
              project.build.target == "host" && project.build.configuration == "debug", "project identity or build settings were not parsed");
        check(project.resolve(project.entryScript) == fs::canonical(fixture.root / "project/src/main.luau"),
              "entry path was not resolved relative to the manifest");
        check(!project.startupScene && project.assetRoots.size() == 1, "optional scene or asset roots were not parsed");
        auto edited = project;
        edited.name = "Edited \"Project\"";
        edited.build.configuration = "release";
        ProjectManager::save(edited);
        const auto reloaded = ProjectManager::open(path);
        check(reloaded.name == edited.name && reloaded.build.configuration == "release" &&
              reloaded.entryScript == edited.entryScript && reloaded.assetRoots == edited.assetRoots,
              "project save did not round-trip manifest fields");
        edited.entryScript = "src/missing.luau";
        bool saveRejected = false;
        try { ProjectManager::save(edited); }
        catch (const std::runtime_error &) { saveRejected = true; }
        check(saveRejected && ProjectManager::open(path).name == reloaded.name,
              "invalid project save modified the existing manifest");
        write(fixture.root / "project/src/main.luau", "local p = Instance.new('Part'); p.Name = 'FromProject'; p.Parent = game.World\n");
        york::engine::World world;
        york::engine::physics::Simulation simulation{world};
        york::engine::LuauRuntime runtime{world, simulation};
        const auto diagnostic = runtime.execute(ProjectManager::readEntryScript(project), project.entryScript.generic_string());
        if (!diagnostic.empty()) throw std::runtime_error(diagnostic);
        check(world.children().size() == 1 && world.children().front()->name() == "FromProject",
              "project entry script did not control the World");
        expectInvalid(path, manifest("src/main.luau", 2), "schemaVersion");
        expectInvalid(path, manifest("src/missing.luau"), "does not exist");
        expectInvalid(path, manifest("../outside.luau"), "cannot contain '..'");
        expectInvalid(path, manifest("/absolute.luau"), "must be relative");
        expectInvalid(path, "{not json", "invalid JSON");
        expectInvalid(path, "{\"schemaVersion\":1,\"schemaVersion\":1}", "duplicate field");
        expectInvalid(path, "{\"schemaVersion\":1,\"unknown\":true}", "unknown field");
        auto invalidBuild = manifest();
        const auto config = invalidBuild.find("debug");
        invalidBuild.replace(config, 5, "invalid");
        expectInvalid(path, invalidBuild, "build configuration");
        std::error_code error;
        fs::create_symlink(fixture.root / "outside.luau", fixture.root / "project/src/escape.luau", error);
        if (error) throw std::runtime_error("cannot create symlink fixture: " + error.message());
        expectInvalid(path, manifest("src/escape.luau"), "escapes root");

        const auto createdPath = fixture.root / "created";
        const auto created = ProjectManager::create(createdPath, "Quoted \"Project\"");
        check(created.name == "Quoted \"Project\"" && fs::is_directory(createdPath / "scenes") &&
              fs::is_regular_file(createdPath / ".gitignore"), "new project template is incomplete");
        write(createdPath / "src/main.luau", "-- preserve me\n");
        bool refused = false;
        try { (void)ProjectManager::create(createdPath, "Other"); }
        catch (const std::runtime_error &) { refused = true; }
        std::ifstream preserved{createdPath / "src/main.luau"};
        std::string line;
        std::getline(preserved, line);
        check(refused && line == "-- preserve me", "project creation overwrote existing files");

        // Asset IDs live in sidecars and survive rename or content edits.
        const auto assetPath = createdPath / "assets/source/asset.png";
        write(assetPath, "not an image");
        york::engine::AssetDatabase assets{created};
        bool missingSidecar = false;
        try { (void)assets.scan(); } catch (const std::runtime_error &) { missingSidecar = true; }
        check(missingSidecar, "unregistered asset was not reported");
        const auto asset = assets.registerSource("assets/source/asset.png");
        check(assets.scan().size() == 1 && assets.find(asset.id).has_value(), "asset identity was not indexed");
        bool invalidImage = false;
        try { assets.inspect(asset); } catch (const std::runtime_error &) { invalidImage = true; }
        check(invalidImage, "corrupt image was accepted");
        fs::copy_file(YORK_TEST_IMAGE, assetPath, fs::copy_options::overwrite_existing);
        assets.inspect(asset);
        fs::rename(assetPath, createdPath / "assets/source/moved.png");
        fs::rename(createdPath / "assets/source/asset.png.yorkasset", createdPath / "assets/source/moved.png.yorkasset");
        const auto moved = assets.scan().front();
        check(moved.id == asset.id && moved.source == "assets/source/moved.png", "asset ID changed after rename");
        write(createdPath / "assets/source/moved.png", "changed content");
        check(assets.scan().front().contentHash != asset.contentHash, "asset content hash did not change");

        const auto authoredDirectory = createdPath / "assets/source/animations";
        fs::create_directories(authoredDirectory);
        const auto authoredPath = authoredDirectory / "wave.yorkanim";
        write(authoredPath, R"({"schemaVersion":1,"name":"Wave","duration":0.5,"channels":[{"target":"Hips","property":"translation","interpolation":"linear","times":[0],"values":[[0,0,0,0]]}],"rest":[]})");
        const auto authored = assets.registerSource("assets/source/animations/wave.yorkanim");
        check(authored.type == "animation", "authored clips are not indexed as animation assets");
        assets.inspect(authored);
        check(assets.scan().size() == 2, "authored clip was not included in an asset scan");
        write(authoredPath, "not an animation");
        bool invalidAnimation = false;
        try { assets.inspect(authored); } catch (const std::runtime_error &) { invalidAnimation = true; }
        check(invalidAnimation, "corrupt authored clip was accepted");

        fs::copy_file(createdPath / "assets/source/moved.png", createdPath / "assets/source/copy.png");
        fs::copy_file(createdPath / "assets/source/moved.png.yorkasset", createdPath / "assets/source/copy.png.yorkasset");
        bool duplicate = false;
        try { (void)assets.scan(); } catch (const std::runtime_error &) { duplicate = true; }
        check(duplicate, "duplicate asset ID was not rejected");

        const auto playground = ProjectManager::open(YORK_PLAYGROUND_PROJECT);
        york::engine::World playgroundWorld;
        york::engine::physics::Simulation playgroundSimulation{playgroundWorld};
        york::engine::LuauRuntime playgroundRuntime{playgroundWorld, playgroundSimulation};
        const auto playgroundError = playgroundRuntime.execute(ProjectManager::readEntryScript(playground),
                                                               playground.entryScript.generic_string());
        if (!playgroundError.empty()) throw std::runtime_error(playgroundError);
        check(playgroundWorld.children().size() == 8, "playground did not create its parts and joints");
        playgroundSimulation.step();
        check(playgroundSimulation.diagnostics().activeConstraints == 3, "playground joints were not registered");
        for (int i = 0; i < 60; ++i) playgroundSimulation.step();
        for (auto *instance : playgroundWorld.children()) {
            if (const auto *part = dynamic_cast<york::engine::Part *>(instance)) {
                const auto position = part->worldPosition();
                check(std::isfinite(position.x) && std::isfinite(position.y) && std::isfinite(position.z),
                      "playground generated a non-finite position");
            }
        }
        check(playgroundRuntime.takeDiagnostics().empty(), "playground produced script callback errors");

    } catch (const std::exception &error) {
        std::cerr << "ProjectTest: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
