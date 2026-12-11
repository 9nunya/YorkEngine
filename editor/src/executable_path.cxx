#include "editor/executable_path.hxx"

#include "engine/platform/platform.hxx"

namespace york::editor {
    std::filesystem::path executableDirectory() {
        return engine::platform::executablePath().parent_path();
    }
}
