#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include "editor/luau_language_service.hxx"

namespace {
    namespace fs = std::filesystem;
    using namespace york::editor;

    void check(const bool condition, const std::string &message) {
        if (!condition)
            throw std::runtime_error(message);
    }

    void write(const fs::path &path, const std::string &text) {
        fs::create_directories(path.parent_path());
        std::ofstream file{path, std::ios::binary};
        file << text;
    }
}

// The embedded language service on a scratch York project: York globals
// type-check, require() follows the runtime's src/ rules, and diagnostics,
// completion, hover and go-to-definition all answer in-process.
int main() {
    const fs::path root = fs::temp_directory_path() / "york-language-service-test";
    try {
        const auto definitions = LuauLanguageService::loadDefinitions();
        check(definitions.has_value(), "YorkEngine.d.luau not found");

        fs::remove_all(root);
        write(root / "Test.yorkproj", "{}\n");
        write(root / "src" / "util.luau",
              "local util = {}\n"
              "function util.double(value: number): number\n"
              "    return value * 2\n"
              "end\n"
              "return util\n");
        const fs::path main = root / "src" / "main.luau";
        const fs::path util = root / "src" / "util.luau";
        write(main, "");

        LuauLanguageService service{root, *definitions};
        check(service.definitionsLoaded(), "definitions failed: " + service.definitionsError());

        // Unsaved buffer content is what gets analysed.
        service.setDocument(main,
            "local util = require(\"util\")\n"
            "local answer: number = util.double(21)\n"
            "local broken: string = 5\n"
            "local part = Instance.new(\"Part\")\n"
            "part.Position = Vector3.new(1, 2, 3)\n"
            "print(answer, part, util.)\n");

        const auto diagnostics = service.diagnostics(main);
        bool typeError = false;
        for (const auto &diagnostic : diagnostics) {
            std::cout << "diagnostic " << diagnostic.start.line + 1 << ": " << diagnostic.message << '\n';
            typeError = typeError || diagnostic.start.line == 2;
        }
        check(typeError, "expected the string/number mismatch on line 3");
        for (const auto &diagnostic : diagnostics)
            check(diagnostic.start.line != 3 && diagnostic.start.line != 4,
                  "York globals (Instance, Vector3) must type-check: " + diagnostic.message);

        // Test files require the built-in york/test module.
        const fs::path testFile = root / "tests" / "sample.test.luau";
        write(testFile, "");
        service.setDocument(testFile,
            "local T = require(\"york/test\")\n"
            "T.describe(\"suite\", function()\n"
            "    T.test(\"case\", function(t) t:expect(1):toBe(1) end)\n"
            "end)\n"
            "T.\n");
        for (const auto &diagnostic : service.diagnostics(testFile)) {
            std::cout << "test-file diagnostic " << diagnostic.start.line + 1 << ": " << diagnostic.message << '\n';
            // Lines 5+ hold the unfinished `T.` used for completion below.
            check(diagnostic.start.line >= 4, "require(\"york/test\") must resolve: " + diagnostic.message);
        }
        bool offersTest = false;
        for (const auto &completion : service.complete(testFile, {4, 2}))
            offersTest = offersTest || completion.label == "describe";
        check(offersTest, "completion after T. should offer describe");

        const std::string hover = service.hover(main, {1, 8});
        check(hover.find("number") != std::string::npos, "hover over answer: " + hover);

        const auto completions = service.complete(main, {5, 25});
        bool offersDouble = false;
        for (const auto &completion : completions)
            offersDouble = offersDouble || completion.label == "double";
        check(offersDouble, "completion after util. should offer double");

        const auto location = service.definition(main, {1, 30});
        check(location.has_value(), "definition of util.double not found");
        check(fs::weakly_canonical(location->path) == fs::weakly_canonical(util) && location->position.line == 1,
              "definition should be util.luau line 2, got " + location->path.string() + ":" +
              std::to_string(location->position.line + 1));

        // Asset completion uses current project records and filters by API site.
        std::vector<york::engine::AssetRecord> assets{
            {"mesh-id", "assets/source/robot.glb", "gltf", ""},
            {"sound-id", "assets/source/step.wav", "audio", ""},
            {"image-id", "assets/source/icon.png", "image", ""},
        };
        service.setAssetProvider([&] { return assets; });
        const auto assetCompletion = [&](const std::string &source) {
            service.setDocument(main, source);
            return service.completeAsset(main, {0, static_cast<int>(source.size())});
        };
        auto choices = assetCompletion("part.MeshAsset = \"ro");
        check(choices.size() == 1 && choices[0].label == "mesh-id" &&
              choices[0].detail.find("robot.glb") != std::string::npos, "mesh completion uses asset name and ID");
        choices = assetCompletion("animator:LoadAnimation(\"");
        check(choices.size() == 1 && choices[0].label == "mesh-id", "animation suggests glTF assets");
        choices = assetCompletion("sound.SoundAsset = '");
        check(choices.size() == 1 && choices[0].label == "sound-id", "sound suggests audio assets");
        choices = assetCompletion("icon.Image = \"");
        check(choices.size() == 1 && choices[0].label == "image-id", "image suggests image assets");
        check(assetCompletion("print(\"").empty() && assetCompletion("-- sound.SoundAsset = \"").empty(),
              "unrelated strings and comments do not suggest assets");
        assets.clear();
        check(assetCompletion("part.MeshAsset = \"").empty(), "removed assets disappear immediately");

        // require() may not leave src/.
        service.setDocument(main, "local escape = require(\"../Test\")\n");
        bool rejected = false;
        for (const auto &diagnostic : service.diagnostics(main))
            rejected = rejected || diagnostic.start.line == 0;
        check(rejected, "require outside src/ must be an error");

        // Fixing the buffer clears the error.
        service.setDocument(main, "local util = require(\"util\")\nlocal ok: number = util.double(2)\n");
        check(service.diagnostics(main).empty(), "clean buffer should have no diagnostics");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        fs::remove_all(root);
        return 1;
    }
    fs::remove_all(root);
    std::cout << "luau language service ok\n";
    return 0;
}
