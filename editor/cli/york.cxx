#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

#include "engine/core/engine.hxx"
#include "engine/ui/shell_service.hxx"
#include "engine/platform/platform.hxx"
#include "engine/project/project.hxx"
#include "engine/project/asset_database.hxx"
#include "editor/editor_log.hxx"
#include "editor/game_builder.hxx"

namespace {
    namespace fs = std::filesystem;

    void usage() {
        std::cerr << "Usage:\n"
                  << "  york new <directory>\n"
                  << "  york validate <project.yorkproj>\n"
                  << "  york run <project.yorkproj> [--host [port] | --join host[:port] [--key HEX] | --name NAME]\n"
                  << "  york serve <project.yorkproj> [--port N] [--keyfile PATH]\n"
                  << "      (dedicated server, no window; prints its public key, kept in .york-server.key so it\n"
                  << "       survives restarts. Clients pass it as --key to be sure of who they are talking to.)\n"
                  << "  york shot <project.yorkproj> <out.png> [--seconds S] [--size WxH] [--panel]\n"
                  << "  york editor <project.yorkproj> [--inspect]\n"
                  << "  york assets <project.yorkproj> list\n"
                  << "  york assets <project.yorkproj> register <project-relative-source>\n"
                  << "  york assets <project.yorkproj> inspect <asset-id>\n"
                  << "  york build <project.yorkproj> <output-directory>\n";
    }

    int launchEditor(const york::engine::Project &project, bool inspect) {
        const fs::path self = york::engine::platform::executablePath();
        if (self.empty()) throw std::runtime_error("cannot locate the york executable");
        const fs::path bin = self.parent_path();
#ifdef _WIN32
        constexpr auto editorName = "york-editor.exe";
#else
        constexpr auto editorName = "york-editor";
#endif
        fs::path editor = bin / editorName;
        if (!fs::is_regular_file(editor)) editor = bin.parent_path() / "editor" / editorName;
        if (!fs::is_regular_file(editor))
            throw std::runtime_error("cannot find york-editor beside york or in the sibling editor build directory");
        std::string program = editor.string();
        std::string manifest = project.manifest.string();
        std::string inspectFlag = "--inspect";
        std::vector<char *> arguments{program.data(), manifest.data()};
        if (inspect) arguments.push_back(inspectFlag.data());
        arguments.push_back(nullptr);
#ifdef _WIN32
        const intptr_t status = _spawnv(_P_WAIT, program.c_str(), arguments.data());
        if (status == -1) throw std::runtime_error("cannot launch york-editor");
        return static_cast<int>(status);
#else
        pid_t child{};
        const int error = posix_spawn(&child, program.c_str(), nullptr, nullptr, arguments.data(), environ);
        if (error) throw std::runtime_error("cannot launch york-editor: " + std::error_code(error, std::generic_category()).message());
        int status{};
        while (waitpid(child, &status, 0) == -1) {
            if (errno != EINTR) throw std::runtime_error("cannot wait for york-editor: " + std::error_code(errno, std::generic_category()).message());
        }
        if (WIFEXITED(status)) return WEXITSTATUS(status);
        if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
        return 1;
#endif
    }

    // A minimal PNG writer (8-bit RGBA, stored deflate blocks): no image
    // library is linked into the CLI, and the shots are for looking at, not
    // for size.
    void writePng(const fs::path &file, const uint32_t width, const uint32_t height, const std::vector<uint8_t> &rgba) {
        std::array<uint32_t, 256> crcTable{};
        for (uint32_t n = 0; n < 256; ++n) {
            uint32_t c = n;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? 0xedb88320u ^ (c >> 1) : c >> 1;
            crcTable[n] = c;
        }
        std::vector<uint8_t> out{0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
        const auto be32 = [](std::vector<uint8_t> &v, const uint32_t x) {
            v.push_back(static_cast<uint8_t>(x >> 24)); v.push_back(static_cast<uint8_t>(x >> 16));
            v.push_back(static_cast<uint8_t>(x >> 8)); v.push_back(static_cast<uint8_t>(x));
        };
        const auto chunk = [&](const char *type, const std::vector<uint8_t> &data) {
            be32(out, static_cast<uint32_t>(data.size()));
            const std::size_t start = out.size();
            out.insert(out.end(), type, type + 4);
            out.insert(out.end(), data.begin(), data.end());
            uint32_t crc = 0xffffffffu;
            for (std::size_t i = start; i < out.size(); ++i) crc = crcTable[(crc ^ out[i]) & 0xffu] ^ (crc >> 8);
            be32(out, crc ^ 0xffffffffu);
        };
        std::vector<uint8_t> header;
        be32(header, width);
        be32(header, height);
        header.insert(header.end(), {8, 6, 0, 0, 0});
        chunk("IHDR", header);

        std::vector<uint8_t> raw;
        raw.reserve(static_cast<std::size_t>(height) * (width * 4 + 1));
        for (uint32_t y = 0; y < height; ++y) {
            raw.push_back(0); // filter: none
            const auto row = rgba.begin() + static_cast<std::ptrdiff_t>(y) * width * 4;
            raw.insert(raw.end(), row, row + static_cast<std::ptrdiff_t>(width) * 4);
        }
        std::vector<uint8_t> z{0x78, 0x01};
        for (std::size_t offset = 0; offset < raw.size(); offset += 65535) {
            const std::size_t length = std::min<std::size_t>(65535, raw.size() - offset);
            z.push_back(offset + length == raw.size() ? 1 : 0);
            z.push_back(static_cast<uint8_t>(length));
            z.push_back(static_cast<uint8_t>(length >> 8));
            z.push_back(static_cast<uint8_t>(~length));
            z.push_back(static_cast<uint8_t>(~length >> 8));
            z.insert(z.end(), raw.begin() + static_cast<std::ptrdiff_t>(offset),
                     raw.begin() + static_cast<std::ptrdiff_t>(offset + length));
        }
        uint32_t a = 1, b = 0;
        for (const uint8_t byte : raw) { a = (a + byte) % 65521u; b = (b + a) % 65521u; }
        be32(z, (b << 16) | a);
        chunk("IDAT", z);
        chunk("IEND", {});
        std::ofstream stream{file, std::ios::binary};
        if (!stream) throw std::runtime_error("cannot write " + file.string());
        stream.write(reinterpret_cast<const char *>(out.data()), static_cast<std::streamsize>(out.size()));
    }

    // Runs the project behind an invisible window at a fixed 60 Hz for
    // `seconds`, then saves the last frame. For looking at the renderer from
    // a script or an agent without putting a window on anyone's screen.
    void shotProject(const york::engine::Project &project, const fs::path &output, const float seconds,
                     const uint32_t width, const uint32_t height, const bool showPanel = false) {
        york::engine::Engine engine{{
            .windowWidth = static_cast<int>(width),
            .windowHeight = static_cast<int>(height),
            .windowTitle = project.name,
            .ambientColor = {0.16f, 0.17f, 0.19f},
            .moduleRoot = project.resolve("src"),
            .fileSystemRoot = project.manifest.parent_path(),
            .windowVisible = false,
            .scriptExecutionBudget = std::chrono::seconds{30},
            .shellUi = true,   // same engine services as `run`, so a shot exercises the player's startup
        }};
        engine.initialize();
        engine.visualEngine().setViewportExtent(vk::Extent2D{width, height});
        const auto diagnostic = engine.startProject(project);
        if (!diagnostic.empty())
            throw std::runtime_error(diagnostic);
        // `--panel`: capture with the F9 debug panel open (and a sample of each notice), to see the engine's own UI.
        if (showPanel)
            if (auto *shell = engine.getService<york::engine::ShellService>()) {
                auto &log = engine.debugLog();
                log.add(york::engine::LogLevel::Output, "hello from a game script");
                log.add(york::engine::LogLevel::Output, "player spawned at 0, 3, 0");
                log.add(york::engine::LogLevel::Warning, "texture 'grass.png' is larger than 4096 px");
                log.add(york::engine::LogLevel::Error, "main.luau:12: attempt to index nil with 'Position'");
                log.add(york::engine::LogLevel::Network, "player 2 joined");
                log.add(york::engine::LogLevel::System, "graphics preset: High");
                shell->toggleDebugPanel();
                shell->showError("Sample error notice: the server sent data this game could not understand.");
            }
        const int frames = std::max(1, static_cast<int>(seconds * 60.0f));
        for (int frame = 0; frame < frames; ++frame) {
            york::platform::Window::pollEvents();
            engine.step(1.0f / 60.0f);
            engine.render();
        }
        const auto captured = engine.visualEngine().captureViewport();
        std::vector<uint8_t> rgba = captured.pixels;
        const bool bgra = captured.format == vk::Format::eB8G8R8A8Srgb || captured.format == vk::Format::eB8G8R8A8Unorm;
        for (std::size_t i = 0; i + 3 < rgba.size(); i += 4) {
            if (bgra) std::swap(rgba[i], rgba[i + 2]);
            rgba[i + 3] = 255;
        }
        writePng(output, captured.extent.width, captured.extent.height, rgba);
        std::cout << "Shot " << output.string() << " (" << captured.extent.width << "x" << captured.extent.height << ")\n";
    }

    void runProject(const york::engine::Project &project, york::engine::EngineConfig flags, const bool serve) {
        york::engine::EngineConfig config{
            .windowTitle = project.name,
            .ambientColor = {0.16f, 0.17f, 0.19f},
            .moduleRoot = project.resolve("src"),
            .fileSystemRoot = project.manifest.parent_path(),
            .scriptExecutionBudget = std::chrono::seconds{10},
            // Same game quality as york-player (built games): scene at one
            // pixel per window point, foliage and terrain trimmed. Env vars
            // YORK_RENDER_SCALE / YORK_FOLIAGE_SCALE / YORK_TERRAIN_DETAIL
            // override (1 = full quality).
            .renderScale = 0.0f, .foliageLodScale = 0.3f, .terrainDetailScale = 0.35f,
                .shadowMapSize = 2048, .lightPostEffects = true, .graphicsPreset = "High",
                .netRole = flags.netRole, .netPort = flags.netPort, .netServer = flags.netServer,
                .netPinKey = flags.netPinKey,
                .netKeyFile = !flags.netKeyFile.empty() ? flags.netKeyFile
                              : (serve || flags.netRole == york::engine::NetworkService::Role::Host)
                                    ? (project.manifest.parent_path() / ".york-server.key").string() : std::string{},
                .playerName = flags.playerName, .shellUi = !serve,
        };
        if (serve) {   // york serve: no window, no player, only the server's half
            config.headless = true;
            config.windowVisible = false;
            config.netRole = york::engine::NetworkService::Role::Server;
        }
        york::engine::Engine engine{config};
        // Same physics allowance as york-player (built games): at most 25 ms
        // of a frame simulating, so a heavy fight degrades to slow motion
        // instead of a catch-up spiral that drags the frame rate down.
        auto settings = engine.simulation().settings();
        settings.workerCount = york::engine::defaultPhysicsWorkerCount();
        settings.frameBudgetSeconds = 1.0f / 40.0f;
        // 4 substeps per 300 Hz tick (engine default 8): ~40% cheaper ragdoll
        // physics for fights; fixtures pass as at 8 (jumps rise a little
        // higher). YORK_PHYSICS_SUBSTEPS=8 restores the old feel.
        settings.substeps = 4;
        engine.simulation().setSettings(settings);
        const auto diagnostic = engine.startProject(project);
        if (!diagnostic.empty())
            throw std::runtime_error(diagnostic);
        engine.run();
    }
}

int main(int argc, char **argv) {
    try {
        if (argc < 3) {
            usage();
            return 2;
        }
        const std::string_view command{argv[1]};
        const std::filesystem::path path{argv[2]};
        if (command == "new") {
            if (argc != 3) {
                usage();
                return 2;
            }
            const auto normalized = path.lexically_normal();
            const std::string name = normalized.filename().string();
            const auto project = york::engine::ProjectManager::create(normalized, name);
            std::cout << "Created " << project.manifest.string() << '\n';
        } else if (command == "validate") {
            if (argc != 3) {
                usage();
                return 2;
            }
            const auto project = york::engine::ProjectManager::open(path);
            std::cout << "Valid project: " << project.name << '\n';
        } else if (command == "run" || command == "serve") {
            york::engine::EngineConfig flags;
            for (int i = 3; i < argc;) {
                const int used = york::engine::parseNetworkFlag(flags, argc, argv, i);
                if (used == 0) { usage(); return 2; }
                i += used;
            }
            runProject(york::engine::ProjectManager::open(path), flags, command == "serve");
        } else if (command == "shot") {
            if (argc < 4) {
                usage();
                return 2;
            }
            float seconds = 4.0f;
            uint32_t width = 1600, height = 900;
            bool showPanel = false;
            for (int i = 4; i < argc; ++i)
                if (std::string_view{argv[i]} == "--panel") {
                    showPanel = true;
                    for (int j = i; j + 1 < argc; ++j) argv[j] = argv[j + 1];   // drop the valueless flag before pairs are read
                    --argc;
                    break;
                }
            for (int i = 4; i + 1 < argc; i += 2) {
                const std::string_view flag{argv[i]};
                if (flag == "--seconds") seconds = std::stof(argv[i + 1]);
                else if (flag == "--size") {
                    const std::string size{argv[i + 1]};
                    const auto x = size.find('x');
                    if (x == std::string::npos) { usage(); return 2; }
                    width = static_cast<uint32_t>(std::stoul(size.substr(0, x)));
                    height = static_cast<uint32_t>(std::stoul(size.substr(x + 1)));
                } else { usage(); return 2; }
            }
            shotProject(york::engine::ProjectManager::open(path), fs::path{argv[3]}, seconds, width, height, showPanel);
        } else if (command == "editor") {
            if (argc != 3 && (argc != 4 || std::string_view{argv[3]} != "--inspect")) {
                usage();
                return 2;
            }
            return launchEditor(york::engine::ProjectManager::open(path), argc == 4);
        } else if (command == "assets") {
            if (argc < 4 || argc > 5) {
                usage();
                return 2;
            }
            const york::engine::AssetDatabase database{york::engine::ProjectManager::open(path)};
            const std::string_view operation{argv[3]};
            if (operation == "list" && argc == 4) {
                for (const auto &asset : database.scan())
                    std::cout << asset.id << "  " << asset.type << "  " << asset.contentHash
                              << "  " << asset.source.generic_string() << '\n';
            } else if (operation == "register" && argc == 5) {
                const auto asset = database.registerSource(fs::path{argv[4]});
                std::cout << "Registered " << asset.source.generic_string() << " as " << asset.id << '\n';
            } else if (operation == "inspect" && argc == 5) {
                const auto asset = database.find(argv[4]);
                if (!asset) throw std::runtime_error("asset ID not found: " + std::string{argv[4]});
                database.inspect(*asset);
                std::cout << "Imported " << asset->source.generic_string() << " (" << asset->type << ")\n";
            } else {
                usage();
                return 2;
            }
        } else if (command == "build") {
            if (argc != 4) {
                usage();
                return 2;
            }
            const auto project = york::engine::ProjectManager::open(path);
            const std::filesystem::path output{argv[3]};
            // The real packaging path: compile Luau to bytecode, GLSL to
            // SPIR-V, cook models, and pack them into a standalone native app
            // that ships no source. Same GameBuilder the editor's Build uses.
            york::editor::EditorLog log;
            york::editor::GameBuilder builder{project, log};
            const auto built = builder.build(output);
            for (const auto &entry : log.entries())
                (entry.level == york::editor::LogLevel::Error ? std::cerr : std::cout) << entry.message << '\n';
            if (!built)
                return 1;
            std::cout << "Built " << project.name << " -> " << built->string() << '\n';
        } else {
            usage();
            return 2;
        }
    } catch (const std::exception &error) {
        std::cerr << "york: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
