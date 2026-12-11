#ifndef YORK_EDITOR_EDITOR_CONFIG_HXX
#define YORK_EDITOR_EDITOR_CONFIG_HXX

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace york::editor {
    // Per-user editor state (D3/D6): recent projects, panel visibility and
    // preferences. Lives in the user's config directory, never in a project.
    struct EditorConfig {
        std::vector<std::filesystem::path> recentProjects;
        // Panel id -> shown. Missing ids use the panel's default.
        std::map<std::string, bool> panels;
        float moveSnap{0.25f};
        float rotateSnap{15.0f};
        bool moveSnapEnabled{true};
        bool rotateSnapEnabled{true};
        float cameraSpeed{12.0f};
        // Autosave interval for crash recovery (D8).
        float autosaveSeconds{120.0f};
        bool breakOnError{true};

        // Empty when there is no home to put config in (then nothing persists).
        [[nodiscard]] static std::filesystem::path directory();
        [[nodiscard]] static EditorConfig load(const std::filesystem::path &directory);
        void save(const std::filesystem::path &directory) const;

        // Moves `manifest` to the front of the recents (max 10).
        void touchRecent(const std::filesystem::path &manifest);
    };
}

#endif // YORK_EDITOR_EDITOR_CONFIG_HXX
