#include "engine/scripting/run_context.hxx"

#include <cctype>

namespace york::engine {
    namespace {
        // Strips surrounding ASCII whitespace from a view.
        [[nodiscard]] std::string_view trim(std::string_view text) noexcept {
            while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
                text.remove_prefix(1);
            while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
                text.remove_suffix(1);
            return text;
        }
    }

    std::string_view runContextName(const RunContext context) noexcept {
        switch (context) {
            case RunContext::Server: return "server";
            case RunContext::Client: return "client";
            case RunContext::Shared: break;
        }
        return "shared";
    }

    RunContext parseRunContext(const std::string_view word) noexcept {
        if (word == "server") return RunContext::Server;
        if (word == "client") return RunContext::Client;
        return RunContext::Shared;
    }

    RunContext scriptRunContext(const std::string_view source) noexcept {
        std::string_view rest = source;
        while (!rest.empty()) {
            const std::size_t newline = rest.find('\n');
            const std::string_view raw = rest.substr(0, newline);
            const std::string_view line = trim(raw);
            rest = newline == std::string_view::npos ? std::string_view{} : rest.substr(newline + 1);

            if (line.empty())
                continue; // blank lines don't end the leading directive run
            if (line.substr(0, 2) == "--") {
                // A `--!context <word>` directive; any other comment is skipped.
                if (line.substr(0, 3) == "--!") {
                    const std::string_view body = trim(line.substr(3));
                    constexpr std::string_view key = "context";
                    if (body.substr(0, key.size()) == key) {
                        const std::string_view after = body.substr(key.size());
                        // Require a separator so "contextual" does not match.
                        if (!after.empty() && std::isspace(static_cast<unsigned char>(after.front())))
                            return parseRunContext(trim(after));
                    }
                }
                continue;
            }
            break; // first real statement: no directive applies
        }
        return RunContext::Shared;
    }

    std::string runContextDirectiveLine(const RunContext context) {
        if (context == RunContext::Shared)
            return {};
        return "--!context " + std::string{runContextName(context)} + "\n";
    }
}
