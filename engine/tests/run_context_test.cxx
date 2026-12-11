#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include "engine/scripting/luau_runtime.hxx"
#include "engine/scripting/run_context.hxx"

namespace {
    namespace fs = std::filesystem;
    using york::engine::RunContext;
    using york::engine::RunContextMask;

    void check(const bool value, const std::string &message) {
        if (!value) throw std::runtime_error(message);
    }

    void write(const fs::path &path, const std::string &text) {
        std::ofstream{path, std::ios::binary} << text;
    }
}

// The run-context model: directive parsing, the launch mask, and the require
// gate that keeps a server-only run from pulling in client logic.
int main() {
    try {
        // ---- directive parsing -------------------------------------------
        check(york::engine::scriptRunContext("--!context server\nreturn {}") == RunContext::Server,
              "server directive");
        check(york::engine::scriptRunContext("--!context client\n") == RunContext::Client, "client directive");
        check(york::engine::scriptRunContext("--!context shared\n") == RunContext::Shared, "shared directive");
        // No directive, a plain comment, or an unrelated one: Shared.
        check(york::engine::scriptRunContext("return {}") == RunContext::Shared, "no directive is shared");
        check(york::engine::scriptRunContext("-- a note\nreturn {}") == RunContext::Shared, "comment is shared");
        // Blank lines and other directives/comments may precede it; strict first.
        check(york::engine::scriptRunContext("--!strict\n\n--!context server\nreturn {}") == RunContext::Server,
              "directive after --!strict and a blank line");
        // The first real statement ends the directive run.
        check(york::engine::scriptRunContext("local x = 1\n--!context server") == RunContext::Shared,
              "directive after code does not apply");
        // A word that merely starts with "context" must not match.
        check(york::engine::scriptRunContext("--!contextual server\n") == RunContext::Shared,
              "contextual must not be read as context");
        // Round-trips through the directive-line writer.
        check(york::engine::scriptRunContext(york::engine::runContextDirectiveLine(RunContext::Server)) ==
                  RunContext::Server, "directive line round-trips server");
        check(york::engine::runContextDirectiveLine(RunContext::Shared).empty(), "shared needs no directive line");

        // ---- launch mask -------------------------------------------------
        check(runsIn(RunContext::Shared, RunContextMask::Local), "shared runs locally");
        check(runsIn(RunContext::Server, RunContextMask::Local), "server runs locally");
        check(runsIn(RunContext::Client, RunContextMask::Local), "client runs locally");
        check(runsIn(RunContext::Shared, RunContextMask::ServerBuild), "shared runs on a server build");
        check(runsIn(RunContext::Server, RunContextMask::ServerBuild), "server runs on a server build");
        check(!runsIn(RunContext::Client, RunContextMask::ServerBuild), "client is excluded from a server build");
        check(runsIn(RunContext::Client, RunContextMask::ClientBuild), "client runs on a client build");
        check(!runsIn(RunContext::Server, RunContextMask::ClientBuild), "server is excluded from a client build");

        // ---- require gate ------------------------------------------------
        const fs::path root = fs::temp_directory_path() / "york-run-context-test";
        fs::remove_all(root);
        fs::create_directories(root);
        write(root / "shared_mod.luau", "return { tag = 'shared' }\n");
        write(root / "client_mod.luau", "--!context client\nreturn { tag = 'client' }\n");

        {
            // A local launch (all contexts) requires anything, client included.
            york::engine::LuauRuntime runtime{std::chrono::milliseconds{200}};
            runtime.setModuleRoot(root);
            check(runtime.execute("assert(require('shared_mod').tag == 'shared')", "main.luau").empty(),
                  "local run cannot require shared module");
            check(runtime.execute("assert(require('client_mod').tag == 'client')", "main.luau").empty(),
                  "local run cannot require client module");
        }
        {
            // A server-only launch: shared still loads, client is refused.
            york::engine::LuauRuntime runtime{std::chrono::milliseconds{200}};
            runtime.setModuleRoot(root);
            runtime.setActiveContexts(RunContextMask::ServerBuild);
            check(runtime.execute("assert(require('shared_mod').tag == 'shared')", "main.luau").empty(),
                  "server run cannot require shared module");
            const std::string denied = runtime.execute("require('client_mod')", "main.luau");
            check(denied.find("client-only") != std::string::npos,
                  "server run must refuse a client-only module: got '" + denied + "'");
        }

        fs::remove_all(root);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cout << "run context ok\n";
    return 0;
}
