#ifndef YORK_ENGINE_TESTING_TEST_RUNNER_HXX
#define YORK_ENGINE_TESTING_TEST_RUNNER_HXX

#include <filesystem>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace york::engine {
    class LuauRuntime;
}

namespace york::engine::testing {
    // How the runner paces frames. Either way every engine steps a fixed
    // 1/60 s frame (physics at its own fixed 1/300 s ticks), and task.wait,
    // animation and the network clock all follow simulated time: "asap" only
    // stops waiting for the wall clock between frames.
    enum class Speed { Asap, Realtime };

    [[nodiscard]] std::optional<Speed> parseSpeed(std::string_view name) noexcept;
    [[nodiscard]] std::string_view speedName(Speed speed) noexcept;

    struct RunnerOptions {
        std::filesystem::path manifest;
        // A test runs if its full name ("tests/x.test.luau > describe > name")
        // contains any of these; empty runs everything.
        std::vector<std::string> filters;
        // Overrides every test's own speed option when set.
        std::optional<Speed> speed;
        // Screenshots and saved images; default <project>/.york/test-out.
        std::filesystem::path outputDirectory;
        // Writes a JUnit XML report here when set.
        std::filesystem::path junitFile;
        bool listOnly{false};
        // Streams every participant's print() output as it happens, instead
        // of only showing it for a failing test.
        bool verbose{false};
        // Visible windows, rendered every frame (watch a test run; pair with
        // a realtime speed). Default: invisible, rendered only on capture.
        bool show{false};
    };

    // Discovers <project>/tests/**/*.test.luau, runs the selected tests and
    // prints a report. Returns the process exit code: 0 every test passed
    // (skips allowed), 1 a test failed or could not load, 77 every selected
    // test was skipped (CTest's skip code), 2 the project or a file could
    // not be read.
    [[nodiscard]] int runTests(const RunnerOptions &options, std::ostream &out);

    // `york test` / `york-test` argument handling: argv[first..] is
    // <project.yorkproj> [filter...] [--speed asap|realtime] [--realtime]
    // [--asap] [--out DIR] [--junit FILE] [--list] [--verbose] [--show].
    // Throws std::invalid_argument for bad arguments; otherwise runTests'
    // exit code.
    [[nodiscard]] int runTestCommand(int argc, char **argv, int first, std::ostream &out);

    // The york/test Luau module source, as the runner provides it.
    [[nodiscard]] std::string_view testModuleSource() noexcept;
}

#endif // YORK_ENGINE_TESTING_TEST_RUNNER_HXX
