#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string_view>

#include "editor/editor_app.hxx"
#include "editor/game_builder.hxx"
#include "editor/runtime_bundle.hxx"
#include "engine/core/engine.hxx"
#include "engine/project/project.hxx"

namespace {
    void usage() {
        std::cerr << "Usage:\n"
                  << "  york-editor [project.yorkproj]\n"
                  << "  york-editor <project.yorkproj> --inspect\n";
    }

    // Validates the project and lists its modules without opening a window
    // (the CI / headless path).
    int inspect(const std::filesystem::path &manifest) {
        namespace fs = std::filesystem;
        const auto project = york::engine::ProjectManager::open(manifest);
        std::cout << "Project: " << project.name << '\n'
                  << "Manifest: " << project.manifest.generic_string() << '\n'
                  << "Entry: " << project.entryScript.generic_string() << '\n'
                  << "Engine: " << project.engineVersion << '\n'
                  << "Target: " << project.build.target << " (" << project.build.configuration << ")\n"
                  << "Modules:\n";
        std::error_code error;
        for (const auto &entry : fs::recursive_directory_iterator(project.resolve("src"), error))
            if (entry.is_regular_file() && entry.path().extension() == ".luau")
                std::cout << "  " << entry.path().lexically_relative(project.manifest.parent_path()).generic_string()
                          << '\n';
        if (error)
            throw std::runtime_error("cannot inspect project sources: " + error.message());
        return 0;
    }
}

int main(int argc, char **argv) {
    york::editor::useBundledVulkan();
    // Engines read their GLSL from the shaders beside this binary or the ones
    // it carries inside itself, so it runs from wherever it is installed.
    if (const auto shaders = york::editor::GameBuilder::findShaders(); !shaders.empty())
        york::engine::setDefaultShaderDirectory(shaders);
    try {
        if (argc > 3) {
            usage();
            return 2;
        }
        if (argc == 3) {
            if (std::string_view{argv[2]} != "--inspect") {
                usage();
                return 2;
            }
            return inspect(argv[1]);
        }
        york::editor::AppOptions options;
        if (argc == 2)
            options.project = std::filesystem::path{argv[1]};
        york::editor::EditorApp app{std::move(options)};
        return app.run();
    } catch (const std::exception &error) {
        std::cerr << "york-editor: " << error.what() << '\n';
        return 1;
    }
}
