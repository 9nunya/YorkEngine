#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string_view>

#include "engine/core/engine.hxx"
#include "engine/platform/platform.hxx"
#include "engine/project/project.hxx"
#include "platform/boot_timeline.hxx"
#include "platform/crash_report.hxx"

namespace {
    namespace fs = std::filesystem;

    // Prefer a project staged beside the player, then a checkout-relative default.
    fs::path findProject(int argc, char **argv, const fs::path &executable) {
        if (argc > 2) {
            std::cerr << "Usage: game [project.yorkproj]\n";
            throw std::runtime_error("too many arguments");
        }
        if (argc == 2)
            return fs::path{argv[1]};

        if (!executable.empty()) {
            const fs::path staged = executable.parent_path() / "projects/ragdollshit/project.yorkproj";
            if (fs::is_regular_file(staged))
                return staged;
        }
#ifdef YORK_DEFAULT_PROJECT
        return fs::path{YORK_DEFAULT_PROJECT};
#else
        return fs::path{"game/projects/ragdollshit/project.yorkproj"};
#endif
    }
}

int main(int argc, char **argv) {
    york::platform::reportCrashes();
    york::platform::boot::begin();
    try {
        const fs::path executable = york::engine::platform::executablePath();
        const auto project = york::engine::ProjectManager::open(findProject(argc, argv, executable));

        york::engine::Engine engine{{
            .windowWidth = 1280,
            .windowHeight = 720,
            .windowTitle = project.name,
            .ambientColor = {0.16f, 0.17f, 0.19f},
            .moduleRoot = project.resolve("src"),
            .shaderDirectory = !executable.empty() && fs::is_directory(executable.parent_path() / "shaders")
                ? executable.parent_path() / "shaders" : fs::path{},
            .fileSystemRoot = project.manifest.parent_path(),
            .scriptExecutionBudget = std::chrono::seconds{2},
            .shellUi = true,   // as the packaged player: a game may replace the loading screen
        }};
        std::cout << "Running " << project.name << " from " << project.manifest.generic_string() << '\n';
        // The window is up and answering events while this boots.
        engine.runWithBoot([&] {
            engine.prefetchProject(project);   // the game's assets decode while the renderer starts
            engine.initialize();
            york::engine::configurePlayerPhysics(engine.simulation());
            const std::string diagnostic = engine.startProject(project);
            if (!diagnostic.empty())
                throw std::runtime_error(diagnostic);
        });
    } catch (const std::exception &error) {
        std::cerr << "game: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
