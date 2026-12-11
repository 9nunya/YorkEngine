#ifndef YORK_EDITOR_NATIVE_DIALOGS_HXX
#define YORK_EDITOR_NATIVE_DIALOGS_HXX

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace york::editor {
    // The operating system's own file chooser (NSOpenPanel, IFileDialog,
    // GTK / xdg portal) through nativefiledialog-extended. Calls block until
    // the user answers; cancel returns nothing. Errors go to `error`.
    struct FileFilter {
        std::string name;
        // Comma separated, no dots: "gltf,glb,obj".
        std::string extensions;
    };

    [[nodiscard]] std::optional<std::filesystem::path> chooseFile(const std::vector<FileFilter> &filters,
                                                                  const std::filesystem::path &start,
                                                                  std::string *error = nullptr);
    [[nodiscard]] std::vector<std::filesystem::path> chooseFiles(const std::vector<FileFilter> &filters,
                                                                 const std::filesystem::path &start,
                                                                 std::string *error = nullptr);
    [[nodiscard]] std::optional<std::filesystem::path> chooseFolder(const std::filesystem::path &start,
                                                                    std::string *error = nullptr);
}

#endif // YORK_EDITOR_NATIVE_DIALOGS_HXX
