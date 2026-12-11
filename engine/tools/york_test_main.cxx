// york-test: runs a project's Luau tests (tests/**/*.test.luau). The same
// runner backs `york test`; this binary exists for player-only builds and CI
// images that ship no editor.
#include <iostream>
#include <string>
#include <string_view>

#include "engine/testing/test_runner.hxx"

namespace {
    void usage() {
        std::cerr << "Usage: york-test <project.yorkproj> [filter...] [--speed asap|realtime] [--realtime]\n"
                     "                 [--out DIR] [--junit FILE] [--list] [--verbose] [--show]\n";
    }
}

int main(const int argc, char **argv) {
    try {
        return york::engine::testing::runTestCommand(argc, argv, 1, std::cout);
    } catch (const std::exception &error) {
        std::cerr << "york-test: " << error.what() << '\n';
        usage();
        return 2;
    }
}
