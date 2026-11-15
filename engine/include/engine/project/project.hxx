#ifndef YORK_ENGINE_PROJECT_PROJECT_HXX
#define YORK_ENGINE_PROJECT_PROJECT_HXX

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace york::engine {
    // Version 1 manifests are JSON; paths are relative to the manifest directory.
    // Project loading validates the manifest but does not start a game or load a scene.
    struct ProjectBuildSettings {
        std::string target;
        std::string configuration;
    };

    struct Project {
        static constexpr unsigned schemaVersion = 1;
        std::filesystem::path manifest;
        std::string name;
        std::string engineVersion;
        std::filesystem::path entryScript;
        std::optional<std::filesystem::path> startupScene;
        std::vector<std::filesystem::path> assetRoots;
        ProjectBuildSettings build;

        // Reject absolute paths, parent traversal, and symlinks that escape the
        // project root. requireExisting also requires the target to exist.
        [[nodiscard]] std::filesystem::path resolve(const std::filesystem::path &relative,
                                                     bool requireExisting = true) const;
    };

    class ProjectManager {
    public:
        // Throws std::runtime_error with a path-specific diagnostic for malformed,
        // unsupported, missing, or unsafe project data.
        [[nodiscard]] static Project open(const std::filesystem::path &manifest);
        // Creates a new directory and never overwrites an existing project.
        [[nodiscard]] static Project create(const std::filesystem::path &directory, std::string name);
        // Validate and save an existing project manifest; never changes its location.
        static void save(const Project &project);
        static void validate(const Project &project);
        // Read the validated project entry point without exposing filesystem
        // access inside the Luau sandbox.
        [[nodiscard]] static std::string readEntryScript(const Project &project);
    };
}

#endif // YORK_ENGINE_PROJECT_PROJECT_HXX
