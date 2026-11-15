#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string_view>

#include "editor/editor_host.hxx"

namespace {
    void usage() {
        std::cerr << "Usage:\n"
                  << "  york-editor <project.yorkproj> [--play]\n"
                  << "  york-editor <project.yorkproj> --inspect\n";
    }
}

int main(int argc, char **argv) {
    try {
        if (argc < 2 || argc > 3) {
            usage();
            return 2;
        }
        bool inspectOnly = false;
        if (argc == 3) {
            const std::string_view flag{argv[2]};
            if (flag == "--inspect") inspectOnly = true;
            else if (flag != "--play") {
                usage();
                return 2;
            }
        }

        york::editor::EditorHost host{std::filesystem::path{argv[1]}};
        return host.run({.inspectOnly = inspectOnly});
    } catch (const std::exception &error) {
        std::cerr << "york-editor: " << error.what() << '\n';
        return 1;
    }
}
