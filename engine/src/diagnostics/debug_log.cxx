#include "engine/diagnostics/debug_log.hxx"

#include <chrono>

namespace york::engine {
    namespace {
        double nowSeconds() {
            return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }
    }

    void DebugLog::add(const LogLevel level, std::string_view text) {
        if (text.size() > kMaxLineBytes)
            text = text.substr(0, kMaxLineBytes);
        const std::lock_guard lock{mutex_};
        if (start_ == 0.0)
            start_ = nowSeconds();
        entries_.push_back({nextId_++, nowSeconds() - start_, level, std::string{text}});
        while (entries_.size() > kCapacity)
            entries_.pop_front();
    }

    std::vector<LogEntry> DebugLog::since(const std::uint64_t afterId) const {
        const std::lock_guard lock{mutex_};
        std::vector<LogEntry> out;
        for (const LogEntry &entry : entries_)
            if (entry.id > afterId)
                out.push_back(entry);
        return out;
    }

    std::uint64_t DebugLog::lastId() const {
        const std::lock_guard lock{mutex_};
        return nextId_ - 1;
    }

    void DebugLog::clear() {
        const std::lock_guard lock{mutex_};
        entries_.clear();
    }
}
