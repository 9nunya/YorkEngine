#ifndef YORK_EDITOR_RUN_TOOL_HXX
#define YORK_EDITOR_RUN_TOOL_HXX

#include <string>
#include <vector>

namespace york::editor {
    struct ToolResult {
        int status{-1};
        std::string output;   // stdout and stderr together
    };
    // Runs a program found on PATH and waits for it.
    [[nodiscard]] ToolResult runTool(const std::vector<std::string> &arguments);
}

#endif // YORK_EDITOR_RUN_TOOL_HXX
