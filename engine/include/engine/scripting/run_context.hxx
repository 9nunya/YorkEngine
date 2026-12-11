#ifndef YORK_ENGINE_RUN_CONTEXT_HXX
#define YORK_ENGINE_RUN_CONTEXT_HXX

#include <cstdint>
#include <string>
#include <string_view>

namespace york::engine {
    // Which responsibility a script belongs to. A script declares its context
    // with a first-lines directive, mirroring Luau's own `--!strict`:
    //
    //     --!context server
    //
    // The context is a property of the script, not its folder, so a script can
    // be renamed or moved without losing it. There is no network here: a local
    // game runs every context in one process and one VM. The context only says
    // which bucket a script owns and which buckets run in a given launch, so a
    // client script and a server script can be told apart and, later, built or
    // run separately without touching their code.
    enum class RunContext : std::uint8_t {
        // Runs in every launch (modules shared by server and client). The safe
        // default when a script declares nothing.
        Shared = 0,
        // Owns authoritative game state; runs in a server or local launch.
        Server = 1,
        // Owns local input and presentation; runs in a client or local launch.
        Client = 2,
    };

    // A set of contexts that are live for one launch. A local game is all three.
    enum class RunContextMask : std::uint8_t {
        None = 0,
        Shared = 1u << static_cast<std::uint8_t>(RunContext::Shared),
        Server = 1u << static_cast<std::uint8_t>(RunContext::Server),
        Client = 1u << static_cast<std::uint8_t>(RunContext::Client),
        // A local, single-process game: every context runs.
        Local = Shared | Server | Client,
        // A dedicated server build: server logic and shared modules only.
        ServerBuild = Shared | Server,
        // A client build: client logic and shared modules only.
        ClientBuild = Shared | Client,
    };

    [[nodiscard]] constexpr RunContextMask operator|(RunContextMask a, RunContextMask b) noexcept {
        return static_cast<RunContextMask>(static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b));
    }

    [[nodiscard]] constexpr RunContextMask maskOf(const RunContext context) noexcept {
        return static_cast<RunContextMask>(1u << static_cast<std::uint8_t>(context));
    }

    // True when a script of this context should run under the given launch mask.
    [[nodiscard]] constexpr bool runsIn(const RunContext context, const RunContextMask mask) noexcept {
        return (static_cast<std::uint8_t>(maskOf(context)) & static_cast<std::uint8_t>(mask)) != 0;
    }

    // The lowercase directive word: "shared", "server" or "client".
    [[nodiscard]] std::string_view runContextName(RunContext context) noexcept;

    // Parses a directive word; Shared for anything unrecognized.
    [[nodiscard]] RunContext parseRunContext(std::string_view word) noexcept;

    // Reads the `--!context <word>` directive from the head of a script.
    // Directives must sit in the leading run of `--!` lines (blank lines and
    // other comments allowed between them), exactly like Luau mode directives;
    // the first real statement ends the search. Shared when none is present.
    [[nodiscard]] RunContext scriptRunContext(std::string_view source) noexcept;

    // The directive line a new script of this context opens with, including the
    // trailing newline. Empty for Shared, which is the default and needs none.
    [[nodiscard]] std::string runContextDirectiveLine(RunContext context);
}

#endif // YORK_ENGINE_RUN_CONTEXT_HXX
