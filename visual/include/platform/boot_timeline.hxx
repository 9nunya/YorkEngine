#ifndef YORK_PLATFORM_BOOT_TIMELINE_HXX
#define YORK_PLATFORM_BOOT_TIMELINE_HXX

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// Where the time between launching the binary and the first frame goes.
// Header-only so any layer (renderer, engine, hosts) can mark a stage without
// a link dependency. Marks are always recorded (a few dozen strings); the
// table is printed to stderr when YORK_BOOT_TIMING=1 is set.
namespace york::platform::boot {
    struct Mark {
        std::string name;
        double milliseconds{};
        bool mainThread{};
    };

    namespace detail {
        struct State {
            std::chrono::steady_clock::time_point epoch{std::chrono::steady_clock::now()};
            std::thread::id mainThread{std::this_thread::get_id()};
            std::mutex mutex;
            std::vector<Mark> marks;
            // Longest stretch the main thread went without pumping window
            // events while the engine was booting: the freeze the user sees.
            double longestPumpGap{};
            unsigned splashFrames{};
            bool reported{};
        };

        inline State &state() {
            static State instance;
            return instance;
        }
    }

    // First call fixes "process start" and the main thread; call it first in main().
    inline void begin() { (void)detail::state(); }

    inline void mark(std::string name) {
        auto &s = detail::state();
        const auto now = std::chrono::steady_clock::now();
        const std::scoped_lock lock{s.mutex};
        s.marks.push_back({std::move(name), std::chrono::duration<double, std::milli>(now - s.epoch).count(),
                           std::this_thread::get_id() == s.mainThread});
    }

    inline void notePumpGap(const double milliseconds) {
        auto &s = detail::state();
        const std::scoped_lock lock{s.mutex};
        if (milliseconds > s.longestPumpGap) s.longestPumpGap = milliseconds;
    }

    inline void noteSplashFrame() {
        auto &s = detail::state();
        const std::scoped_lock lock{s.mutex};
        ++s.splashFrames;
    }

    // Milliseconds since begin() (or the first mark): "process start" for the timeline.
    [[nodiscard]] inline double elapsedMilliseconds() {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - detail::state().epoch).count();
    }

    [[nodiscard]] inline std::vector<Mark> marks() {
        auto &s = detail::state();
        const std::scoped_lock lock{s.mutex};
        return s.marks;
    }

    [[nodiscard]] inline double longestPumpGap() {
        auto &s = detail::state();
        const std::scoped_lock lock{s.mutex};
        return s.longestPumpGap;
    }

    [[nodiscard]] inline bool enabled() {
        static const bool on = [] {
            const char *value = std::getenv("YORK_BOOT_TIMING");
            return value != nullptr && value[0] != '\0' && value[0] != '0';
        }();
        return on;
    }

    // Prints the table once (later calls are no-ops), when timing is enabled.
    inline void report() {
        if (!enabled()) return;
        auto &s = detail::state();
        std::vector<Mark> copy;
        double gap = 0.0;
        unsigned frames = 0;
        {
            const std::scoped_lock lock{s.mutex};
            if (s.reported) return;
            s.reported = true;
            copy = s.marks;
            gap = s.longestPumpGap;
            frames = s.splashFrames;
        }
        std::fprintf(stderr, "[boot] %-34s %10s %9s  thread\n", "stage", "at (ms)", "step");
        double previous = 0.0;
        for (const Mark &entry : copy) {
            std::fprintf(stderr, "[boot] %-34s %10.1f %+9.1f  %s\n", entry.name.c_str(), entry.milliseconds,
                         entry.milliseconds - previous, entry.mainThread ? "main" : "boot");
            previous = entry.milliseconds;
        }
        std::fprintf(stderr, "[boot] longest main-thread event-pump gap while booting: %.1f ms\n", gap);
        std::fprintf(stderr, "[boot] loading-screen frames drawn during boot: %u\n", frames);
    }
}

#endif // YORK_PLATFORM_BOOT_TIMELINE_HXX
