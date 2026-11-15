#ifndef YORK_EDITOR_EDITOR_HOST_HXX
#define YORK_EDITOR_EDITOR_HOST_HXX

#include <filesystem>

#include "engine/project/project.hxx"

namespace york::editor {
    struct EditorOptions {
        // Inspect validates the project and prints its source modules without
        // creating a Vulkan window. This is the CI/headless editor path.
        bool inspectOnly{};
    };

    // Owns the project selection and the Engine's lifetime. The eventual
    // Explorer/Inspector UI attaches to this class; keeping project loading
    // here means the game player, CLI, and editor all use one contract.
    class EditorHost {
    public:
        explicit EditorHost(std::filesystem::path manifest);

        EditorHost(const EditorHost &) = delete;
        EditorHost &operator=(const EditorHost &) = delete;

        [[nodiscard]] int run(const EditorOptions &options);
        [[nodiscard]] const engine::Project &project() const noexcept { return project_; }

    private:
        void printProject() const;
        int inspect() const;

        engine::Project project_;
    };
}

#endif // YORK_EDITOR_EDITOR_HOST_HXX
