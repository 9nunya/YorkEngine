#ifndef YORK_EDITOR_EDITOR_LOG_HXX
#define YORK_EDITOR_EDITOR_LOG_HXX

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace york::editor {
    enum class LogLevel : std::uint8_t { Info, Warning, Error };
    // Where an entry came from; the Output panel filters on it.
    enum class LogSource : std::uint8_t { Editor, Script, Engine, Assets, Build };

    struct LogEntry {
        LogLevel level{};
        LogSource source{};
        std::string message;
        // A "file.luau:12" reference found in the message, if any; the Output
        // panel turns it into a link that opens the script at that line.
        std::string file;
        int line{};
        double time{};
    };

    // Everything the Output panel shows (E3): editor events, script print()
    // and errors, engine diagnostics, asset and build results.
    class EditorLog {
    public:
        void add(LogLevel level, LogSource source, std::string message);
        void info(LogSource source, std::string message) { add(LogLevel::Info, source, std::move(message)); }
        void warning(LogSource source, std::string message) { add(LogLevel::Warning, source, std::move(message)); }
        void error(LogSource source, std::string message) { add(LogLevel::Error, source, std::move(message)); }
        void clear();

        [[nodiscard]] const std::vector<LogEntry> &entries() const noexcept { return entries_; }
        [[nodiscard]] std::size_t count(LogLevel level) const noexcept { return counts_[static_cast<int>(level)]; }
        // Bumped on every change, so views can cheaply follow new output.
        [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }
        // Most recent error message (status bar), empty if none since clear().
        [[nodiscard]] const std::string &lastError() const noexcept { return lastError_; }

        // Finds the first "name.luau:<line>" in text.
        static bool findSourceReference(std::string_view text, std::string &file, int &line);

    private:
        static constexpr std::size_t kLimit = 5000;
        std::vector<LogEntry> entries_;
        std::size_t counts_[3]{};
        std::uint64_t revision_{};
        std::string lastError_;
    };
}

#endif // YORK_EDITOR_EDITOR_LOG_HXX
