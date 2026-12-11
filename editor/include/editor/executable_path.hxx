#ifndef YORK_EDITOR_EXECUTABLE_PATH_HXX
#define YORK_EDITOR_EXECUTABLE_PATH_HXX

#include <filesystem>

namespace york::editor {
    // Folder of the running york-editor binary (empty if the platform cannot
    // tell). Files shipped beside the editor (fonts/, YorkEngine.d.luau) are
    // found relative to it, so the editor works outside the checkout.
    [[nodiscard]] std::filesystem::path executableDirectory();
}

#endif // YORK_EDITOR_EXECUTABLE_PATH_HXX
