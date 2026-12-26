#include <cstdio>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <string>
#include <system_error>
#include <vector>

#include "platform/boot_timeline.hxx"
#include "platform/crash_report.hxx"
#include "engine/core/engine.hxx"
#include "engine/pack/game_pack.hxx"
#include "engine/platform/platform.hxx"
#include "engine/project/project.hxx"

// Last: it defines words the engine's headers use as names.
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

// york-player: the runtime every built game ships (F5). It carries no
// project of its own; it finds the game beside itself:
//
//   macOS   <Game>.app/Contents/MacOS/<Game>
//           <Game>.app/Contents/Resources/{game/project.yorkproj, shaders/, vulkan/icd.d/}
//           <Game>.app/Contents/Frameworks/*.dylib
//   others  <Game>/<Game>[.exe] and <Game>/resources/{game/, shaders/}
namespace {
    namespace fs = std::filesystem;

    [[nodiscard]] fs::path executableDirectory() {
        const fs::path self = york::engine::platform::executablePath();
        return self.empty() ? fs::current_path() : self.parent_path();
    }

    [[nodiscard]] fs::path resourceDirectory(const fs::path &executable) {
        std::error_code error;
        const fs::path bundle = executable.parent_path() / "Resources";
        if (fs::is_directory(bundle, error))
            return bundle;
        return executable / "resources";
    }

    void setEnvironment(const char *name, const fs::path &value) {
        york::engine::platform::setEnvironment(name, value.string());
    }

    // Use the Vulkan loader and driver shipped in the bundle, so the game
    // does not depend on the player having the Vulkan SDK installed.
    void useBundledVulkan(const fs::path &executable, const fs::path &resources) {
        std::error_code error;
        const fs::path icd = resources / "vulkan" / "icd.d" / "MoltenVK_icd.json";
        if (fs::is_regular_file(icd, error)) {
            setEnvironment("VK_DRIVER_FILES", icd);
            setEnvironment("VK_ICD_FILENAMES", icd);
        }
        // The loader when the bundle has one, else MoltenVK by itself.
        for (const fs::path &library : {executable.parent_path() / "Frameworks" / "libvulkan.1.dylib",
                                        resources / "vulkan" / "libMoltenVK.dylib"}) {
            if (!fs::is_regular_file(library, error))
                continue;
            setEnvironment("YORK_VULKAN_LOADER", library);
            // Errors only: MoltenVK otherwise lists the whole device at startup.
            if (std::getenv("MVK_CONFIG_LOG_LEVEL") == nullptr)
                york::engine::platform::setEnvironment("MVK_CONFIG_LOG_LEVEL", "1");
            break;
        }
    }
}

int main(int argc, char **argv) {
    york::platform::reportCrashes();
    york::platform::boot::begin();
    try {
        const fs::path executable = executableDirectory();
        const fs::path resources = resourceDirectory(executable);
        bool check = false;
        // Hidden-window self-check: render a few real frames through the whole
        // packed pipeline (bytecode scripts, SPIR-V shaders, cooked meshes,
        // startup scene) offscreen, then exit. Stronger than --check, and it
        // never opens a visible window.
        bool renderCheck = false;
        int renderFrames = 3;
        // --bench N: the real (overlapped) game loop in a hidden window for N
        // frames, for YORK_FRAME_TIMING measurements of what a player gets.
        int benchFrames = 0;
        // --bench N --size WxH: the window it is measured in.
        int benchWidth = 1280, benchHeight = 720;
        fs::path manifest = resources / "game" / "project.yorkproj";
        york::engine::EngineConfig netFlags;   // --host / --join / --dedicated / --name
        for (int i = 1; i < argc; ++i) {
            const std::string_view argument{argv[i]};
            if (argument == "--check") check = true;
            else if (argument == "--render-check") {
                renderCheck = true;
                if (i + 1 < argc) { // optional frame count
                    try { renderFrames = std::max(1, std::stoi(argv[i + 1])); ++i; } catch (...) {}
                }
            } else if (argument == "--bench" && i + 1 < argc) {
                try { benchFrames = std::max(1, std::stoi(argv[++i])); } catch (...) {}
            } else if (argument == "--size" && i + 1 < argc) {
                int width = 0, height = 0;
                if (std::sscanf(argv[++i], "%dx%d", &width, &height) == 2 && width > 0 && height > 0) {
                    benchWidth = width;
                    benchHeight = height;
                }
            } else if (const int used = york::engine::parseNetworkFlag(netFlags, argc, argv, i); used > 0) {
                i += used - 1;
            } else manifest = fs::path{argv[i]};
        }
        // A built game carries its content as a pack: beside the executable
        // (macOS bundle), or appended to the executable itself (single file).
        // Only its index is read here: the window must not wait for the rest.
        std::error_code error;
        std::optional<york::engine::pack::GamePack> loaded;
        for (const fs::path &candidate : {resources / "game.ypak", executable.parent_path() / "game.ypak",
                                          executable / argv[0]}) {
            if (loaded)
                break;
            if (fs::is_regular_file(candidate, error))
                loaded = york::engine::pack::GamePack::readFrom(candidate);
        }
        if (!loaded) {
            // Single-file build: the pack is appended to this executable. A large
            // Windows game has it beside itself, under its own name.
            const fs::path self = york::engine::platform::executablePath();
            if (!self.empty())
                loaded = york::engine::pack::GamePack::readFrom(self);
#if defined(_WIN32)
            if (!loaded && !self.empty()) {
                loaded = york::engine::pack::GamePack::readFrom(fs::path{self}.replace_extension(".ypak"));
                // The program was renamed: the only data there is.
                std::vector<fs::path> others;
                if (!loaded)
                    for (const auto &entry : fs::directory_iterator(self.parent_path(), error))
                        if (entry.path().extension() == ".ypak")
                            others.push_back(entry.path());
                if (others.size() == 1)
                    loaded = york::engine::pack::GamePack::readFrom(others.front());
                if (!loaded && argc == 1 && !fs::is_regular_file(manifest, error)) {
                    const std::wstring name = self.stem().wstring();
                    MessageBoxW(nullptr, (name + L".ypak, the game's data, is missing. Keep it in the same folder as " +
                                          name + L".exe.").c_str(), name.c_str(), MB_OK | MB_ICONERROR);
                    return 1;
                }
            }
#endif
        }

        if (loaded) {
            const auto meta = york::engine::pack::decodeMeta(loaded->read(york::engine::pack::kMetaEntry).value());
            if (check) {
                std::cout << "ok: " << meta.name << '\n';
                return 0;
            }
            useBundledVulkan(executable, resources);
            auto pack = std::make_shared<const york::engine::pack::GamePack>(std::move(*loaded));
            york::engine::Engine engine{{
                .windowWidth = benchWidth, .windowHeight = benchHeight, .windowTitle = meta.name,
                .ambientColor = {0.16f, 0.17f, 0.19f},
                .windowVisible = !renderCheck && benchFrames == 0,
                // Same allowance as the development host (york run): a game
                // building a scene or a menu in one callback must not be cut off.
                .scriptExecutionBudget = std::chrono::seconds{2},
                // Shipped-game quality: scene at one pixel per window point,
                // trees/grass/terrain pulled to the 120 fps budget. The
                // YORK_RENDER_SCALE / YORK_FOLIAGE_SCALE / YORK_TERRAIN_DETAIL
                // env vars override (1 = full quality).
                .renderScale = 0.0f, .foliageLodScale = 0.3f, .terrainDetailScale = 0.35f,
                .shadowMapSize = 2048, .lightPostEffects = true, .graphicsPreset = renderCheck || benchFrames > 0 ? "High" : "Auto",
                .netRole = netFlags.netRole, .netPort = netFlags.netPort, .netServer = netFlags.netServer, .netPinKey = netFlags.netPinKey, .netKeyFile = netFlags.netKeyFile,
                .playerName = netFlags.playerName, .shellUi = true,
            }};
            engine.setPack(pack);
            const auto boot = [&] {
                engine.prefetchPack();   // the game's assets decode while the renderer starts
                engine.initialize();
                york::engine::configurePlayerPhysics(engine.simulation());
                const std::string diagnostic = engine.startPackedGame();
                if (!diagnostic.empty())
                    throw std::runtime_error(diagnostic);
            };
            if (renderCheck) {
                boot();
                for (int frame = 0; frame < renderFrames; ++frame) {
                    engine.step(1.0f / 60.0f);
                    engine.render();
                }
                std::cout << "rendered: " << meta.name << " (" << renderFrames << " frames)\n";
                return 0;
            }
            engine.setFrameLimit(benchFrames);
            // The window is up and answering events while the engine boots.
            engine.runWithBoot(boot);
            return 0;
        }

        // Development fallback: run an unpacked project by manifest path.
        const auto project = york::engine::ProjectManager::open(manifest);
        york::engine::ProjectManager::validate(project);
        if (check) {
            std::cout << "ok: " << project.name << '\n';
            return 0;
        }
        useBundledVulkan(executable, resources);
        const fs::path shaders = resources / "shaders";
        york::engine::Engine engine{{
            .windowWidth = benchWidth, .windowHeight = benchHeight, .windowTitle = project.name,
            .ambientColor = {0.16f, 0.17f, 0.19f},
            .moduleRoot = project.resolve("src"),
            .shaderDirectory = fs::is_directory(shaders, error) ? shaders : fs::path{},
            .fileSystemRoot = project.manifest.parent_path(),
            .windowVisible = !renderCheck && benchFrames == 0,
            .scriptExecutionBudget = std::chrono::seconds{2},
                // Shipped-game quality: scene at one pixel per window point,
                // trees/grass/terrain pulled to the 120 fps budget. The
                // YORK_RENDER_SCALE / YORK_FOLIAGE_SCALE / YORK_TERRAIN_DETAIL
                // env vars override (1 = full quality).
                .renderScale = 0.0f, .foliageLodScale = 0.3f, .terrainDetailScale = 0.35f,
                .shadowMapSize = 2048, .lightPostEffects = true, .graphicsPreset = renderCheck || benchFrames > 0 ? "High" : "Auto",
                .netRole = netFlags.netRole, .netPort = netFlags.netPort, .netServer = netFlags.netServer, .netPinKey = netFlags.netPinKey, .netKeyFile = netFlags.netKeyFile,
                .playerName = netFlags.playerName, .shellUi = true,
        }};
        const auto boot = [&] {
            engine.prefetchProject(project);   // the game's assets decode while the renderer starts
            engine.initialize();
            york::engine::configurePlayerPhysics(engine.simulation());
            const std::string diagnostic = engine.startProject(project);
            if (!diagnostic.empty())
                throw std::runtime_error(diagnostic);
        };
        if (renderCheck) {
            boot();
            for (int frame = 0; frame < renderFrames; ++frame) {
                engine.step(1.0f / 60.0f);
                engine.render();
            }
            std::cout << "rendered: " << project.name << " (" << renderFrames << " frames)\n";
            return 0;
        }
        engine.setFrameLimit(benchFrames);
        engine.runWithBoot(boot);
    } catch (const std::exception &error) {
        std::cerr << "york-player: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
