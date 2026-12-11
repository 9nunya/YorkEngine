#include "engine/project/project.hxx"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <set>
#include <stdexcept>
#include <string_view>

#include "simdjson.h"

namespace york::engine {
    namespace {
        namespace fs = std::filesystem;

        [[noreturn]] void invalid(const fs::path &manifest, const std::string &message) {
            throw std::runtime_error(manifest.string() + ": " + message);
        }

        std::string requiredString(simdjson::dom::object object, const char *key, const fs::path &manifest) {
            std::string_view value;
            const auto error = object[key].get(value);
            if (error || value.empty() || value.find('\0') != std::string_view::npos)
                invalid(manifest, std::string{"expected nonempty string for '"} + key + "'");
            return std::string{value};
        }

        std::string jsonString(std::string_view text) {
            if (!simdjson::validate_utf8(text.data(), text.size()))
                throw std::invalid_argument("project name must be valid UTF-8");
            static constexpr char hex[] = "0123456789abcdef";
            std::string result{"\""};
            for (unsigned char ch : text) {
                if (ch == '"' || ch == '\\') {
                    result += '\\';
                    result += static_cast<char>(ch);
                } else if (ch < 0x20) {
                    result += "\\u00";
                    result += hex[ch >> 4];
                    result += hex[ch & 0xf];
                } else result += static_cast<char>(ch);
            }
            return result + '"';
        }

        void writeNewFile(const fs::path &path, std::string_view content) {
            std::ofstream file{path, std::ios::binary};
            if (!file || !(file << content) || !file.flush())
                throw std::runtime_error("cannot write project file: " + path.string());
        }

        bool within(const fs::path &root, const fs::path &candidate) {
            auto parent = root.begin();
            auto child = candidate.begin();
            for (; parent != root.end(); ++parent, ++child)
                if (child == candidate.end() || *parent != *child) return false;
            return true;
        }
    }

    std::filesystem::path Project::resolve(const fs::path &relative, bool requireExisting) const {
        if (relative.empty() || relative.native().find(fs::path::value_type{}) != fs::path::string_type::npos ||
            relative.is_absolute() || relative.has_root_name() || relative.has_root_directory())
            invalid(manifest, "project path must be relative: " + relative.string());
        for (const auto &component : relative)
            if (component == "..") invalid(manifest, "project path cannot contain '..': " + relative.string());
        std::error_code error;
        const fs::path root = fs::canonical(manifest.parent_path(), error);
        if (error) invalid(manifest, "cannot resolve project directory: " + error.message());
        const fs::path result = fs::weakly_canonical(root / relative, error);
        if (error || !within(root, result))
            invalid(manifest, "project path escapes root or cannot be resolved: " + relative.string());
        if (requireExisting && !fs::exists(result, error))
            invalid(manifest, "project path does not exist: " + relative.string());
        if (error) invalid(manifest, "cannot inspect project path: " + relative.string() + ": " + error.message());
        return result;
    }

    Project ProjectManager::open(const fs::path &path) {
        std::error_code error;
        const fs::path manifest = fs::canonical(path, error);
        if (error || !fs::is_regular_file(manifest))
            invalid(path, "project manifest does not exist or is not a regular file");
        if (manifest.extension() != ".yorkproj") invalid(manifest, "expected a .yorkproj manifest");

        simdjson::dom::parser parser;
        simdjson::dom::element document;
        const auto parseError = parser.load(manifest.string()).get(document);
        if (parseError) invalid(manifest, std::string{"invalid JSON: "} + simdjson::error_message(parseError));
        simdjson::dom::object object;
        if (document.get(object)) invalid(manifest, "manifest must be a JSON object");
        std::set<std::string> keys;
        for (auto field : object) {
            const std::string key{field.key};
            if (!keys.insert(key).second) invalid(manifest, "duplicate field: " + key);
            if (key != "schemaVersion" && key != "name" && key != "engineVersion" &&
                key != "entryScript" && key != "startupScene" && key != "assetRoots" && key != "build" && key != "net")
                invalid(manifest, "unknown field: " + key);
        }
        std::uint64_t version{};
        if (object["schemaVersion"].get(version) || version != Project::schemaVersion)
            invalid(manifest, "unsupported or missing schemaVersion (expected 1)");
        Project result;
        result.manifest = manifest;
        result.name = requiredString(object, "name", manifest);
        result.engineVersion = requiredString(object, "engineVersion", manifest);
        result.entryScript = requiredString(object, "entryScript", manifest);
        const auto startup = object["startupScene"];
        if (startup.error() != simdjson::NO_SUCH_FIELD) {
            if (startup.error()) invalid(manifest, "invalid startupScene");
            if (!startup.is_null()) result.startupScene = requiredString(object, "startupScene", manifest);
        }
        simdjson::dom::array roots;
        if (object["assetRoots"].get(roots)) invalid(manifest, "expected array for 'assetRoots'");
        for (const auto value : roots) {
            std::string_view root;
            if (value.get(root) || root.empty() || root.find('\0') != std::string_view::npos)
                invalid(manifest, "assetRoots entries must be nonempty strings");
            result.assetRoots.emplace_back(root);
        }
        simdjson::dom::object build;
        if (object["build"].get(build)) invalid(manifest, "expected object for 'build'");
        std::set<std::string> buildKeys;
        for (auto field : build) {
            const std::string key{field.key};
            if (!buildKeys.insert(key).second) invalid(manifest, "duplicate build field: " + key);
            if (key != "target" && key != "configuration") invalid(manifest, "unknown build field: " + key);
        }
        simdjson::dom::object net;
        if (const auto netField = object["net"]; netField.error() != simdjson::NO_SUCH_FIELD) {
            if (netField.get(net)) invalid(manifest, "expected object for 'net'");
            for (auto field : net) {
                const std::string key{field.key};
                if (key != "strict") invalid(manifest, "unknown net field: " + key);
                bool strict = true;
                if (field.value.get(strict)) invalid(manifest, "net.strict must be true or false");
                result.strictNet = strict;
            }
        }
        result.build.target = requiredString(build, "target", manifest);
        result.build.configuration = requiredString(build, "configuration", manifest);
        if (result.build.configuration != "debug" && result.build.configuration != "release")
            invalid(manifest, "build configuration must be 'debug' or 'release'");
        validate(result);
        return result;
    }

    Project ProjectManager::create(const fs::path &directory, std::string name) {
        if (directory.empty() || name.empty() || name.find('\0') != std::string::npos)
            throw std::invalid_argument("project directory and name must not be empty");
        const std::string encodedName = jsonString(name);
        std::error_code error;
        if (!fs::create_directory(directory, error))
            throw std::runtime_error("cannot create new project directory '" + directory.string() + "': " +
                                     (error ? error.message() : "already exists"));
        // Creation never replaces existing paths. If an I/O error interrupts it,
        // leave the partial directory in place and report its location.
        try {
            fs::create_directories(directory / "src");
            fs::create_directories(directory / "scenes");
            fs::create_directories(directory / "assets/source");
            writeNewFile(directory / ".gitignore", ".york/\n");
            writeNewFile(directory / "src/main.luau", "-- Project entry point.\n");
            writeNewFile(directory / "project.yorkproj",
                         "{\n  \"schemaVersion\": 1,\n  \"name\": " + encodedName +
                         ",\n  \"engineVersion\": \"0.1.0\",\n  \"entryScript\": \"src/main.luau\",\n"
                         "  \"startupScene\": null,\n  \"assetRoots\": [\"assets/source\"],\n"
                         "  \"build\": {\"target\": \"host\", \"configuration\": \"debug\"}\n}\n");
            return open(directory / "project.yorkproj");
        } catch (const std::exception &error) {
            throw std::runtime_error("project creation incomplete at '" + directory.string() + "': " + error.what());
        }
    }

    void ProjectManager::save(const Project &project) {
        if (project.manifest.extension() != ".yorkproj" || !fs::is_regular_file(project.manifest))
            invalid(project.manifest, "cannot save: existing .yorkproj manifest required");
        validate(project);
        std::string content = "{\n  \"schemaVersion\": 1,\n  \"name\": " + jsonString(project.name) +
            ",\n  \"engineVersion\": " + jsonString(project.engineVersion) +
            ",\n  \"entryScript\": " + jsonString(project.entryScript.generic_string()) +
            ",\n  \"startupScene\": " + (project.startupScene ? jsonString(project.startupScene->generic_string()) : "null") +
            ",\n  \"assetRoots\": [";
        for (std::size_t i = 0; i < project.assetRoots.size(); ++i) {
            if (i) content += ", ";
            content += jsonString(project.assetRoots[i].generic_string());
        }
        content += "],\n  \"build\": {\"target\": " + jsonString(project.build.target) +
            ", \"configuration\": " + jsonString(project.build.configuration) + "}";
        if (!project.strictNet) content += ",\n  \"net\": {\"strict\": false}";
        content += "\n}\n";

        // Stage next to the manifest and rename only after a successful write;
        // a failed save must not truncate the original project file.
        static std::atomic<unsigned long long> sequence{0};
        fs::path temporary;
        std::error_code error;
        for (int attempt = 0; attempt < 100; ++attempt) {
            temporary = project.manifest.parent_path() /
                (".york-save-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                 "-" + std::to_string(sequence.fetch_add(1)));
            if (fs::create_directory(temporary, error)) break;
            if (error) invalid(project.manifest, "cannot create save staging directory: " + error.message());
            temporary.clear();
        }
        if (temporary.empty()) invalid(project.manifest, "cannot allocate save staging directory");
        try {
            const fs::path staged = temporary / "project.yorkproj";
            writeNewFile(staged, content);
            fs::rename(staged, project.manifest, error);
            if (error) invalid(project.manifest, "cannot replace manifest: " + error.message());
        } catch (...) {
            std::error_code ignored;
            fs::remove_all(temporary, ignored);
            throw;
        }
        fs::remove(temporary, error);
        if (error) invalid(project.manifest, "saved but cannot remove staging directory: " + error.message());
    }

    std::string ProjectManager::readEntryScript(const Project &project) {
        const fs::path path = project.resolve(project.entryScript);
        std::ifstream file{path, std::ios::binary};
        if (!file) invalid(project.manifest, "cannot read entryScript: " + project.entryScript.string());
        const std::string source{std::istreambuf_iterator<char>{file}, {}};
        if (file.bad()) invalid(project.manifest, "failed reading entryScript: " + project.entryScript.string());
        return source;
    }

    void ProjectManager::validate(const Project &project) {
        if (project.name.empty() || project.engineVersion.empty() || project.name.find('\0') != std::string::npos ||
            project.engineVersion.find('\0') != std::string::npos) invalid(project.manifest, "project identity is invalid");
        if (project.build.target.empty() || project.build.target.find('\0') != std::string::npos ||
            (project.build.configuration != "debug" && project.build.configuration != "release"))
            invalid(project.manifest, "project build settings are invalid");
        const fs::path entry = project.resolve(project.entryScript);
        if (entry.extension() != ".luau" || !fs::is_regular_file(entry))
            invalid(project.manifest, "entryScript must be a .luau file");
        if (project.startupScene && !fs::is_regular_file(project.resolve(*project.startupScene)))
            invalid(project.manifest, "startupScene must be a regular file");
        for (const auto &root : project.assetRoots)
            if (!fs::is_directory(project.resolve(root))) invalid(project.manifest, "asset root must be a directory: " + root.string());
    }
}
