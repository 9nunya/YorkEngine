#include "editor/editor_log.hxx"

#include <cctype>
#include <chrono>
#include <iostream>

namespace york::editor {
    namespace {
        [[nodiscard]] double now() {
            using namespace std::chrono;
            static const auto start = steady_clock::now();
            return duration<double>(steady_clock::now() - start).count();
        }

        [[nodiscard]] bool isPathCharacter(const char c) {
            return std::isalnum(static_cast<unsigned char>(c)) || c == '/' || c == '_' || c == '-' || c == '.';
        }
    }

    bool EditorLog::findSourceReference(const std::string_view text, std::string &file, int &line) {
        for (std::size_t at = text.find(".luau:"); at != std::string_view::npos; at = text.find(".luau:", at + 1)) {
            std::size_t begin = at;
            while (begin > 0 && isPathCharacter(text[begin - 1]))
                --begin;
            std::size_t digits = at + 6;
            int value = 0;
            while (digits < text.size() && text[digits] >= '0' && text[digits] <= '9')
                value = value * 10 + (text[digits++] - '0');
            if (digits == at + 6 || begin == at)
                continue;
            file = std::string{text.substr(begin, at + 5 - begin)};
            line = value;
            return true;
        }
        return false;
    }

    void EditorLog::add(const LogLevel level, const LogSource source, std::string message) {
        LogEntry entry{.level = level, .source = source, .message = std::move(message), .time = now()};
        findSourceReference(entry.message, entry.file, entry.line);
        if (level == LogLevel::Error)
            lastError_ = entry.message.substr(0, entry.message.find('\n'));
        // Mirrored to the terminal so a crash still leaves a trail.
        (level == LogLevel::Error ? std::cerr : std::cout) << entry.message << '\n';
        if (entries_.size() >= kLimit) {
            entries_.erase(entries_.begin(), entries_.begin() + kLimit / 10);
            counts_[0] = counts_[1] = counts_[2] = 0;
            for (const LogEntry &kept : entries_)
                ++counts_[static_cast<int>(kept.level)];
        }
        ++counts_[static_cast<int>(level)];
        entries_.push_back(std::move(entry));
        ++revision_;
    }

    void EditorLog::clear() {
        entries_.clear();
        counts_[0] = counts_[1] = counts_[2] = 0;
        lastError_.clear();
        ++revision_;
    }
}
