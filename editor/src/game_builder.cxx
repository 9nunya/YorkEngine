#include "editor/game_builder.hxx"
#include "editor/runtime_bundle.hxx"

#include <cstdio>
#include <cstdlib>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#include "Luau/Compiler.h"
#include "engine/scripting/luau_runtime.hxx"
#include "assets/gltf_importer.hxx"
#include "assets/obj_importer.hxx"
#include "editor/executable_path.hxx"
#include "engine/animation/animation_document.hxx"
#include "engine/audio/audio_decode.hxx"
#include "engine/pack/cooked_assets.hxx"
#include "engine/pack/game_pack.hxx"
#include "engine/project/asset_database.hxx"
#include "engine/scene/scene_document.hxx"
#include "render/render_pipeline.hxx"
#include "render/shader.hxx"
#include "render/shader_program.hxx"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

namespace york::editor {
    namespace fs = std::filesystem;

    namespace {
        struct ToolResult {
            int status{-1};
            std::string output;
        };

#if defined(_WIN32)
        // One command-line argument quoted the way CommandLineToArgvW and the
        // MSVC runtime parse it back.
        [[nodiscard]] std::wstring quoteArgument(const std::wstring &argument) {
            if (!argument.empty() && argument.find_first_of(L" \t\n\v\"") == std::wstring::npos)
                return argument;
            std::wstring quoted = L"\"";
            for (auto it = argument.begin();; ++it) {
                std::size_t backslashes = 0;
                while (it != argument.end() && *it == L'\\') { ++it; ++backslashes; }
                if (it == argument.end()) {
                    quoted.append(backslashes * 2, L'\\');
                    break;
                }
                if (*it == L'"') {
                    quoted.append(backslashes * 2 + 1, L'\\');
                } else {
                    quoted.append(backslashes, L'\\');
                }
                quoted.push_back(*it);
            }
            quoted.push_back(L'"');
            return quoted;
        }
#endif

        [[nodiscard]] ToolResult runTool(const std::vector<std::string> &arguments) {
            ToolResult result;
#if defined(_WIN32)
            // stdout and stderr share one pipe, as on the other platforms.
            SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
            HANDLE readEnd = nullptr, writeEnd = nullptr;
            if (!CreatePipe(&readEnd, &writeEnd, &inherit, 0))
                return result;
            SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);
            std::wstring commandLine;
            for (const std::string &argument : arguments) {
                if (!commandLine.empty()) commandLine.push_back(L' ');
                commandLine += quoteArgument(fs::path{argument}.wstring());
            }
            STARTUPINFOW startup{};
            startup.cb = sizeof(startup);
            startup.dwFlags = STARTF_USESTDHANDLES;
            startup.hStdOutput = writeEnd;
            startup.hStdError = writeEnd;
            startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
            PROCESS_INFORMATION process{};
            const BOOL started = CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, TRUE,
                                                CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
            CloseHandle(writeEnd);
            if (!started) {
                CloseHandle(readEnd);
                result.output = "cannot run " + arguments.front();
                return result;
            }
            char buffer[4096];
            DWORD count = 0;
            while (ReadFile(readEnd, buffer, sizeof(buffer), &count, nullptr) && count > 0)
                result.output.append(buffer, count);
            CloseHandle(readEnd);
            WaitForSingleObject(process.hProcess, INFINITE);
            DWORD status = 1;
            GetExitCodeProcess(process.hProcess, &status);
            CloseHandle(process.hThread);
            CloseHandle(process.hProcess);
            result.status = static_cast<int>(status);
#else
            int pipeFds[2];
            if (::pipe(pipeFds) != 0)
                return result;
            posix_spawn_file_actions_t actions;
            posix_spawn_file_actions_init(&actions);
            posix_spawn_file_actions_adddup2(&actions, pipeFds[1], STDOUT_FILENO);
            posix_spawn_file_actions_adddup2(&actions, pipeFds[1], STDERR_FILENO);
            posix_spawn_file_actions_addclose(&actions, pipeFds[0]);
            std::vector<char *> argv;
            for (const std::string &argument : arguments)
                argv.push_back(const_cast<char *>(argument.c_str()));
            argv.push_back(nullptr);
            pid_t pid{};
            const int spawned = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
            posix_spawn_file_actions_destroy(&actions);
            ::close(pipeFds[1]);
            if (spawned != 0) {
                ::close(pipeFds[0]);
                result.output = "cannot run " + arguments.front();
                return result;
            }
            char buffer[4096];
            for (ssize_t count; (count = ::read(pipeFds[0], buffer, sizeof(buffer))) > 0;)
                result.output.append(buffer, static_cast<std::size_t>(count));
            ::close(pipeFds[0]);
            int status = 0;
            ::waitpid(pid, &status, 0);
            result.status = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
#endif
            return result;
        }

        [[nodiscard]] std::string executableName(const std::string &projectName) {
            std::string name;
            for (const char c : projectName)
                if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == ' ')
                    name += c;
            return name.empty() ? std::string{"Game"} : name;
        }

        [[nodiscard]] bool isSystemLibrary(const std::string &path) {
            return path.starts_with("/System/") || path.starts_with("/usr/lib/");
        }

        [[nodiscard]] std::vector<std::string> linkedLibraries(const fs::path &binary) {
            std::vector<std::string> libraries;
            const ToolResult otool = runTool({"otool", "-L", binary.string()});
            std::istringstream lines{otool.output};
            std::string line;
            std::getline(lines, line);
            while (std::getline(lines, line)) {
                const auto start = line.find_first_not_of(" \t");
                const auto end = line.find(" (compatibility");
                if (start == std::string::npos || end == std::string::npos)
                    continue;
                libraries.push_back(line.substr(start, end - start));
            }
            return libraries;
        }

        [[nodiscard]] std::optional<fs::path> resolveLibrary(const std::string &reference) {
            std::error_code error;
            if (!reference.starts_with("@")) {
                if (fs::is_regular_file(reference, error))
                    return fs::canonical(reference, error);
                return std::nullopt;
            }
            const std::string name = fs::path{reference}.filename().string();
            for (const char *directory : {"/opt/homebrew/lib", "/usr/local/lib"}) {
                const fs::path candidate = fs::path{directory} / name;
                if (fs::is_regular_file(candidate, error))
                    return fs::canonical(candidate, error);
            }
            return std::nullopt;
        }

        [[nodiscard]] std::optional<fs::path> findFirst(const std::vector<fs::path> &candidates) {
            std::error_code error;
            for (const fs::path &candidate : candidates)
                if (fs::is_regular_file(candidate, error))
                    return fs::canonical(candidate, error);
            return std::nullopt;
        }

        [[nodiscard]] render::ShaderStage stageOf(const fs::path &shader) {
            return shader.extension() == ".vert" ? render::ShaderStage::Vertex : render::ShaderStage::Fragment;
        }
    }

    GameBuilder::GameBuilder(const engine::Project &project, EditorLog &log) : project_{project}, log_{log} {}

    bool GameBuilder::fail(const std::string &message) {
        log_.error(LogSource::Build, message);
        return false;
    }

    // YORK_PLAYER names a player outright; then one beside this binary (a
    // build tree, or an install that ships it); then the one this binary
    // carries inside itself (unpacked to the user cache on first use).
    fs::path GameBuilder::findRuntime() {
        std::error_code error;
#if defined(_WIN32)
        constexpr const char *name = "york-player.exe";
#else
        constexpr const char *name = "york-player";
#endif
        if (const char *forced = std::getenv("YORK_PLAYER"); forced != nullptr && *forced != '\0')
            return fs::is_regular_file(forced, error) ? fs::path{forced} : fs::path{};
        if (const fs::path beside = executableDirectory() / name; fs::is_regular_file(beside, error))
            return beside;
        if (const auto bundle = runtimeBundleDirectory())
            if (fs::is_regular_file(*bundle / name, error))
                return *bundle / name;
        return {};
    }

    fs::path GameBuilder::findShaders() {
        std::error_code error;
        const fs::path beside = executableDirectory() / "shaders";
        if (fs::is_directory(beside, error))
            return beside;
        if (const auto bundle = runtimeBundleDirectory())
            if (fs::is_directory(*bundle / "shaders", error))
                return *bundle / "shaders";
#if defined(YORK_DEV_SHADER_DIR)
        if (fs::is_directory(YORK_DEV_SHADER_DIR, error))
            return YORK_DEV_SHADER_DIR;
#endif
        return {};
    }

    // compileScripts is now part of buildPack; this stays for the header.
    bool GameBuilder::compileScripts() { return true; }

    bool GameBuilder::bundleLibraries(const fs::path &binary, const fs::path &frameworks) {
        std::vector<fs::path> pending{binary};
        std::set<std::string> copied;
        while (!pending.empty()) {
            const fs::path current = pending.back();
            pending.pop_back();
            for (const std::string &reference : linkedLibraries(current)) {
                if (isSystemLibrary(reference))
                    continue;
                const std::string name = fs::path{reference}.filename().string();
                const std::string bundled = "@executable_path/../Frameworks/" + name;
                if (reference == bundled)
                    continue;
                if (!copied.contains(name)) {
                    const auto source = resolveLibrary(reference);
                    if (!source)
                        return fail("Cannot find " + reference + ", needed by " + current.filename().string());
                    const fs::path target = frameworks / name;
                    std::error_code error;
                    fs::copy_file(*source, target, fs::copy_options::overwrite_existing, error);
                    if (error)
                        return fail("Cannot copy " + name + ": " + error.message());
                    fs::permissions(target, fs::perms::owner_write, fs::perm_options::add, error);
                    if (const ToolResult id = runTool({"install_name_tool", "-id", bundled, target.string()}); id.status != 0)
                        return fail("Cannot rename " + name + ": " + id.output);
                    copied.insert(name);
                    pending.push_back(target);
                }
                const ToolResult change = runTool({"install_name_tool", "-change", reference, bundled, current.string()});
                if (change.status != 0)
                    return fail("Cannot relink " + current.filename().string() + ": " + change.output);
            }
        }
        log_.info(LogSource::Build, "Bundled " + std::to_string(copied.size()) + " librar" + (copied.size() == 1 ? "y" : "ies"));
        return true;
    }

    bool GameBuilder::bundleVulkan(const fs::path &frameworks, const fs::path &resources) {
        std::vector<fs::path> loaderCandidates;
        std::vector<fs::path> driverCandidates;
        if (const char *sdk = std::getenv("VULKAN_SDK")) {
            loaderCandidates.push_back(fs::path{sdk} / "lib" / "libvulkan.1.dylib");
            driverCandidates.push_back(fs::path{sdk} / "lib" / "libMoltenVK.dylib");
        }
        for (const char *directory : {"/opt/homebrew/lib", "/usr/local/lib"}) {
            loaderCandidates.push_back(fs::path{directory} / "libvulkan.1.dylib");
            driverCandidates.push_back(fs::path{directory} / "libMoltenVK.dylib");
        }
        const auto loader = findFirst(loaderCandidates);
        const auto driver = findFirst(driverCandidates);
        if (!loader || !driver)
            return fail("Cannot find the Vulkan loader and MoltenVK to ship with the game "
                        "(install the Vulkan SDK or `brew install vulkan-loader molten-vk`).");
        std::error_code error;
        for (const auto &[source, name] : {std::pair{*loader, "libvulkan.1.dylib"}, std::pair{*driver, "libMoltenVK.dylib"}}) {
            const fs::path target = frameworks / name;
            fs::copy_file(source, target, fs::copy_options::overwrite_existing, error);
            if (error)
                return fail(std::string{"Cannot copy "} + name + ": " + error.message());
            fs::permissions(target, fs::perms::owner_write, fs::perm_options::add, error);
            const ToolResult id = runTool({"install_name_tool", "-id",
                                           std::string{"@executable_path/../Frameworks/"} + name, target.string()});
            if (id.status != 0)
                return fail(std::string{"Cannot rename "} + name + ": " + id.output);
            if (!bundleLibraries(target, frameworks))
                return false;
        }
        const fs::path icd = resources / "vulkan" / "icd.d";
        fs::create_directories(icd, error);
        engine::scene::writeFileAtomically(icd / "MoltenVK_icd.json",
            "{\n  \"file_format_version\": \"1.0.0\",\n  \"ICD\": {\n"
            "    \"library_path\": \"../../../Frameworks/libMoltenVK.dylib\",\n"
            "    \"api_version\": \"1.3.0\",\n    \"is_portability_driver\": true\n  }\n}\n");
        return true;
    }

    void GameBuilder::writeInfoPlist(const fs::path &contents, const std::string &executable) {
        std::string identifier;
        for (const char c : executable)
            if (std::isalnum(static_cast<unsigned char>(c)))
                identifier += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        engine::scene::writeFileAtomically(contents / "Info.plist",
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\">\n<dict>\n"
            "  <key>CFBundleExecutable</key><string>" + executable + "</string>\n"
            "  <key>CFBundleIdentifier</key><string>games.york." + identifier + "</string>\n"
            "  <key>CFBundleName</key><string>" + executable + "</string>\n"
            "  <key>CFBundleDisplayName</key><string>" + project_.name + "</string>\n"
            "  <key>CFBundlePackageType</key><string>APPL</string>\n"
            "  <key>CFBundleShortVersionString</key><string>1.0</string>\n"
            "  <key>CFBundleVersion</key><string>1</string>\n"
            "  <key>LSMinimumSystemVersion</key><string>13.0</string>\n"
            "  <key>NSHighResolutionCapable</key><true/>\n"
            "</dict>\n</plist>\n");
    }

    // Compiles all content (Luau -> bytecode, GLSL -> SPIR-V, models -> cooked
    // bundles, scenes) into one pack. No source goes in. Returns false and
    // logs on any Luau or shader error, before anything is written.
    bool GameBuilder::buildPack(engine::pack::GamePack &pack) {
        const fs::path sourceRoot = project_.resolve("src");
        std::error_code error;

        // Luau modules -> bytecode, keyed by "foo/bar.luau".
        std::size_t modules = 0;
        bool scriptsOk = true;
        for (fs::recursive_directory_iterator it{sourceRoot, error}, end; !error && it != end; it.increment(error)) {
            if (!it->is_regular_file(error) || it->path().extension() != ".luau")
                continue;
            const std::string module = it->path().lexically_relative(sourceRoot).generic_string();
            const std::string source = engine::scene::readFile(it->path());
            Luau::CompileOptions options;
            options.mutableGlobals = engine::luauMutableGlobals();
            const std::string bytecode = Luau::compile(source, options, {});
            if (!bytecode.empty() && bytecode[0] == 0) {
                scriptsOk = false;
                log_.error(LogSource::Build, module + bytecode.substr(1));
                continue;
            }
            pack.put(std::string{engine::pack::kLuauPrefix} + module, bytecode);
            ++modules;
        }
        if (!scriptsOk)
            return fail("Fix the Luau errors above before building.");

        // Shaders -> SPIR-V, keyed by file name.
        const fs::path shaderDir = findShaders();
        if (shaderDir.empty())
            return fail("Engine shaders are missing: none beside the editor and none embedded in it.");
        const render::ShaderCompiler compiler;
        std::size_t shaders = 0;
        for (const render::ShaderMeta &meta : render::RenderPipeline::engineShaders()) {
            const std::string name{meta.name};
            const fs::path file = shaderDir / name;
            const std::string glsl = render::expandIncludes(engine::scene::readFile(file), shaderDir);
            const std::vector<std::uint32_t> words = compiler.compile(glsl, stageOf(file), name);
            if (words.empty())
                return fail("Shader failed to compile: " + name);
            ++shaders;
            pack.put(std::string{engine::pack::kShaderPrefix} + name,
                     std::string{reinterpret_cast<const char *>(words.data()), words.size() * sizeof(std::uint32_t)});
        }

        // Scenes -> pack entries "scene/<stem>".
        std::string startupEntry;
        // Not every game has scenes; resolve without requiring the directory.
        const fs::path scenesDir = project_.resolve("scenes", false);
        if (fs::is_directory(scenesDir, error)) {
            for (const auto &entry : fs::directory_iterator(scenesDir, error)) {
                if (entry.path().extension() != engine::scene::kExtension)
                    continue;
                const std::string key = std::string{engine::pack::kScenePrefix} + entry.path().stem().string();
                pack.put(key, engine::scene::readFile(entry.path()));
                if (project_.startupScene && project_.resolve(*project_.startupScene) == entry.path())
                    startupEntry = key;
            }
        }

        // Models -> cooked bundles, audio -> the encoded file (validated), both
        // keyed by stable asset id.
        std::size_t cooked = 0;
        std::size_t sounds = 0;
        std::size_t images = 0;
        try {
            const engine::AssetDatabase database{project_};
            for (const auto &record : database.scan()) {
                if (record.type == "audio") {
                    std::string encoded = engine::scene::readFile(project_.resolve(record.source));
                    (void)engine::audio::probe(encoded);
                    pack.put(std::string{engine::pack::kAudioPrefix} + record.id, std::move(encoded));
                    ++sounds;
                    continue;
                }
                if (record.type == "motion") {
                    database.inspect(record);
                    pack.put(std::string{engine::pack::kMotionPrefix} + record.id,
                             engine::scene::readFile(project_.resolve(record.source)));
                    continue;
                }
                if (record.type == "image" || record.type == "font") {
                    database.inspect(record);
                    const auto prefix = record.type == "image" ? engine::pack::kImagePrefix : engine::pack::kFontPrefix;
                    pack.put(std::string{prefix} + record.id, engine::scene::readFile(project_.resolve(record.source)));
                    if (record.type == "image") ++images;
                    continue;
                }
                types::VisualAssetBundle bundle;
                const fs::path source = project_.resolve(record.source);
                if (record.type == "gltf")
                    bundle = assets::GltfImporter{}.load(source);
                else if (record.type == "obj")
                    bundle = assets::ObjImporter{}.load(source);
                else if (record.type == "animation") {
                    database.inspect(record);
                    bundle.name = record.source.stem().string();
                    bundle.animations.push_back(
                        engine::parseAnimationDocument(engine::scene::readFile(source)));
                } else
                    continue; // unsupported formats do not have a runtime representation
                pack.put(std::string{engine::pack::kMeshPrefix} + record.id, engine::pack::cookBundle(bundle));
                ++cooked;
            }
        } catch (const std::exception &assetError) {
            return fail(std::string{"Cannot cook an asset: "} + assetError.what());
        }

        // Manifest replacement: name, entry module, startup scene entry.
        const std::string entryModule = project_.resolve(project_.entryScript)
                                            .lexically_relative(sourceRoot).generic_string();
        if (pack.find(std::string{engine::pack::kLuauPrefix} + entryModule) == nullptr)
            return fail("The entry script is not under src/: " + entryModule);
        pack.put(std::string{engine::pack::kMetaEntry},
                 engine::pack::encodeMeta({project_.name, entryModule, startupEntry, project_.strictNet}));
        log_.info(LogSource::Build, "Packed " + std::to_string(modules) + " script(s), " + std::to_string(shaders) + " shaders, " +
                  std::to_string(cooked) + " model(s), " + std::to_string(sounds) + " sound(s), " +
                  std::to_string(images) + " image(s)");
        return true;
    }

    std::optional<fs::path> GameBuilder::build(const fs::path &outputFolder) {
        log_.info(LogSource::Build, "Building " + project_.name + " (Release)");
        const fs::path runtime = findRuntime();
        if (runtime.empty()) {
            std::string why;
            (void) runtimeBundleDirectory(&why);
            fail("No york-player runtime: none beside " + executableDirectory().string() +
                 ", YORK_PLAYER is unset, and the embedded one is unavailable (" + why + ").");
            return std::nullopt;
        }

        engine::pack::GamePack pack;
        if (!buildPack(pack))
            return std::nullopt;
        // A per-build seed so two games do not share the same masked bytes.
        std::random_device entropy;
        const std::uint64_t seed = (static_cast<std::uint64_t>(entropy()) << 32) ^ entropy() ^ 0x59'4F'52'4B'01ull;
        const std::string executable = executableName(project_.name);

        try {
#if defined(__APPLE__)
            // codesign rejects data appended after a signed executable, so the
            // pack is a resource inside the bundle rather than glued onto the
            // binary. The .app is still the single artifact that ships.
            //
            // The bundle is assembled and signed in a private temporary folder
            // and only then moved to the output. Folders the system watches
            // (~/Documents and ~/Desktop under iCloud, File Provider) put
            // Finder info back on new files faster than xattr can strip it,
            // and codesign refuses that as "detritus".
            const fs::path destination = outputFolder / (executable + ".app");
            std::error_code error;
            const fs::path staging = fs::temp_directory_path() /
                ("york-build-" + std::to_string(seed & 0xFFFF'FFFFull));
            fs::remove_all(staging, error);
            const fs::path app = staging / (executable + ".app");
            const fs::path contents = app / "Contents";
            const fs::path macos = contents / "MacOS";
            const fs::path resources = contents / "Resources";
            const fs::path frameworks = contents / "Frameworks";
            fs::create_directories(macos);
            fs::create_directories(frameworks);
            fs::create_directories(resources);
            const fs::path binary = macos / executable;
            fs::copy_file(runtime, binary, fs::copy_options::overwrite_existing);
            fs::permissions(binary, fs::perms::owner_write, fs::perm_options::add, error);
            pack.writeTo(resources / "game.ypak", seed);
            if (!bundleLibraries(binary, frameworks) || !bundleVulkan(frameworks, resources))
                return std::nullopt;
            writeInfoPlist(contents, executable);
            // Finder and copied files leave extended attributes (quarantine,
            // resource forks) that codesign refuses as "detritus"; strip them.
            runTool({"xattr", "-cr", app.string()});
            const ToolResult sign = runTool({"codesign", "--force", "--deep", "--sign", "-", app.string()});
            if (sign.status != 0) {
                fs::remove_all(staging, error);
                fail("Code signing failed: " + sign.output);
                return std::nullopt;
            }
            // The old build goes first, then the signed bundle moves in: a
            // rename on the same volume, else a copy that keeps the signature
            // (ditto preserves the bundle exactly; attributes the destination
            // folder adds afterwards do not break an existing signature).
            fs::create_directories(outputFolder, error);
            fs::remove_all(destination, error);
            if (error) {
                fs::remove_all(staging, error);
                fail("Could not replace the previous build at " + destination.string() + ": " + error.message());
                return std::nullopt;
            }
            fs::rename(app, destination, error);
            if (error) {
                error.clear();
                const ToolResult copied = runTool({"ditto", app.string(), destination.string()});
                if (copied.status != 0) {
                    fs::remove_all(staging, error);
                    fail("Could not move the build to " + destination.string() + ": " + copied.output);
                    return std::nullopt;
                }
            }
            fs::remove_all(staging, error);
            const fs::path product = destination;
            const fs::path checkBinary = destination / "Contents" / "MacOS" / executable;
#else
            // Single file: the pack is appended to a private copy of the player.
            const fs::path product = outputFolder /
#if defined(_WIN32)
                (executable + ".exe");
#else
                executable;
#endif
            std::error_code error;
            fs::create_directories(outputFolder, error);
            fs::copy_file(runtime, product, fs::copy_options::overwrite_existing, error);
            if (error) {
                fail("Cannot write the game: " + error.message());
                return std::nullopt;
            }
            fs::permissions(product, fs::perms::owner_exec | fs::perms::owner_write, fs::perm_options::add, error);
            pack.appendTo(product, seed);
#if defined(_WIN32)
            // A runtime linked against DLLs (a vcpkg dynamic triplet copies
            // them beside york-player.exe) needs them beside the game too.
            for (const auto &entry : fs::directory_iterator(runtime.parent_path(), error)) {
                if (entry.path().extension() != ".dll")
                    continue;
                fs::copy_file(entry.path(), outputFolder / entry.path().filename(),
                              fs::copy_options::overwrite_existing, error);
                if (error) {
                    fail("Cannot copy " + entry.path().filename().string() + ": " + error.message());
                    return std::nullopt;
                }
            }
#endif
            const fs::path checkBinary = product;
#endif
            // Launch once: proves the libraries resolve and the pack loads.
            const ToolResult check = runTool({checkBinary.string(), "--check"});
            if (check.status != 0) {
                fail("The built game does not start: " + check.output);
                return std::nullopt;
            }
            log_.info(LogSource::Build, "Built " + product.generic_string());
            return product;
        } catch (const std::exception &error) {
            fail(std::string{"Build failed: "} + error.what());
            return std::nullopt;
        }
    }
}
