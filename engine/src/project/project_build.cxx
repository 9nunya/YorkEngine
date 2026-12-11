#include "engine/project/project.hxx"

#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>

namespace york::engine {
    namespace fs = std::filesystem;

    namespace {
        bool containsPath(const fs::path &root, const fs::path &candidate) {
            auto part = candidate.begin();
            for (auto component = root.begin(); component != root.end(); ++component, ++part)
                if (part == candidate.end() || *part != *component) return false;
            return true;
        }
    }

    // Stages an authoring project into a runnable output directory. This is the
    // project builder seam: when a native packaging backend lands it can emit
    // the player and cooked assets into this same layout without changing the
    // caller or the manifest contract. Shared by `york build` and the editor.
    void ProjectManager::build(const Project &project, const fs::path &output) {
        std::error_code error;
        const fs::path sourceRoot = fs::canonical(project.manifest.parent_path());
        const fs::path target = fs::weakly_canonical(output, error);
        if (error) throw std::runtime_error("cannot resolve build output: " + error.message());
        if (containsPath(target, sourceRoot))
            throw std::runtime_error("build output cannot be the project directory or one of its ancestors");
        for (const char *directory : {"src", "scenes", "assets"}) {
            const auto input = fs::weakly_canonical(sourceRoot / directory, error);
            if (error) throw std::runtime_error("cannot resolve project input: " + error.message());
            if (containsPath(input, target))
                throw std::runtime_error("build output cannot be inside project source directory '" + std::string{directory} + "'");
        }
        fs::create_directories(output, error);
        if (error)
            throw std::runtime_error("cannot create build output '" + output.string() + "': " + error.message());

        fs::copy_file(project.manifest, output / "project.yorkproj",
                      fs::copy_options::overwrite_existing, error);
        if (error)
            throw std::runtime_error("cannot stage project manifest: " + error.message());

        for (const char *directory : {"src", "scenes", "assets"}) {
            const fs::path source = sourceRoot / directory;
            if (!fs::is_directory(source))
                continue;
            // Recursive copy preserves project-relative require paths and asset
            // references. Generated .york state is cache, never build input.
            for (const auto &entry : fs::recursive_directory_iterator(source)) {
                const fs::path relative = entry.path().lexically_relative(sourceRoot);
                if (entry.is_symlink())
                    throw std::runtime_error("cannot stage symlink: " + relative.generic_string());
                if (relative.generic_string().starts_with(".york"))
                    continue;
                const fs::path destination = output / relative;
                if (entry.is_directory()) {
                    fs::create_directories(destination, error);
                } else if (entry.is_regular_file()) {
                    fs::create_directories(destination.parent_path(), error);
                    if (!error)
                        fs::copy_file(entry.path(), destination, fs::copy_options::overwrite_existing, error);
                }
                if (error)
                    throw std::runtime_error("cannot stage '" + relative.generic_string() + "': " + error.message());
            }
        }

        // Reopen the staged manifest so a broken copy fails the build rather
        // than producing a directory that only fails at launch time.
        (void)ProjectManager::open(output / "project.yorkproj");
    }
}
