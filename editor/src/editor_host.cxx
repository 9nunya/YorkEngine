#include "editor/editor_host.hxx"

#include <iostream>
#include <stdexcept>
#include <string>
#include <system_error>

#include "engine/core/engine.hxx"

namespace york::editor {
    namespace fs = std::filesystem;

    EditorHost::EditorHost(fs::path manifest)
        : project_{engine::ProjectManager::open(manifest)} {}

    void EditorHost::printProject() const {
        std::cout << "Project: " << project_.name << '\n'
                  << "Manifest: " << project_.manifest.generic_string() << '\n'
                  << "Entry: " << project_.entryScript.generic_string() << '\n'
                  << "Engine: " << project_.engineVersion << '\n'
                  << "Target: " << project_.build.target << " ("
                  << project_.build.configuration << ")\n";
    }

    int EditorHost::inspect() const {
        printProject();
        const fs::path sourceRoot = project_.resolve("src");
        std::cout << "Modules:\n";
        std::error_code error;
        for (const auto &entry : fs::recursive_directory_iterator(sourceRoot, error)) {
            if (error)
                throw std::runtime_error("cannot inspect project sources: " + error.message());
            if (!entry.is_regular_file() || entry.path().extension() != ".luau")
                continue;
            std::cout << "  " << entry.path().lexically_relative(project_.manifest.parent_path()).generic_string()
                      << '\n';
        }
        return 0;
    }

    int EditorHost::run(const EditorOptions &options) {
        if (options.inspectOnly)
            return inspect();
        if (project_.startupScene)
            throw std::runtime_error("startup scene loading is not implemented yet");

        printProject();
        // The host drives the same Engine that a packaged player uses. The
        // viewport is the window for now; panel overlays can attach around
        // Engine::run without changing project or VM ownership.
        engine::Engine engine{{
            .windowTitle = "YorkEditor | " + project_.name,
            .ambientColor = {0.16f, 0.17f, 0.19f},
            .moduleRoot = project_.resolve("src"),
            .fileSystemRoot = project_.manifest.parent_path(),
        }};
        engine.initialize();

        const std::string source = engine::ProjectManager::readEntryScript(project_);
        const std::string diagnostic =
            engine.scripting().execute(source, project_.entryScript.generic_string());
        if (!diagnostic.empty())
            throw std::runtime_error(diagnostic);

        std::cout << "Playing " << project_.name << " (close the window to return)\n";
        engine.run();
        return 0;
    }
}
