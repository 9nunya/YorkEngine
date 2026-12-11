#ifndef YORK_ENGINE_DIAGNOSTICS_DEBUG_LOG_HXX
#define YORK_ENGINE_DIAGNOSTICS_DEBUG_LOG_HXX

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace york::engine {
    enum class LogLevel : std::uint8_t { Output, Warning, Error, Network, System };

    struct LogEntry {
        std::uint64_t id{};
        double time{};   // seconds since the log was created
        LogLevel level{LogLevel::Output};
        std::string text;
    };

    // The client's console: everything a game prints, warns or fails with, plus
    // network and engine events, kept in a bounded ring so the F9 panel (and
    // anything else) can read it. Thread-safe; writers never block on readers.
    class DebugLog {
    public:
        static constexpr std::size_t kCapacity = 4000;
        static constexpr std::size_t kMaxLineBytes = 2048;

        void add(LogLevel level, std::string_view text);
        // Entries newer than `afterId` (0 = all retained), oldest first.
        [[nodiscard]] std::vector<LogEntry> since(std::uint64_t afterId) const;
        [[nodiscard]] std::uint64_t lastId() const;
        void clear();

    private:
        mutable std::mutex mutex_;
        std::deque<LogEntry> entries_;
        std::uint64_t nextId_{1};
        double start_{};
    };
}

#endif // YORK_ENGINE_DIAGNOSTICS_DEBUG_LOG_HXX
