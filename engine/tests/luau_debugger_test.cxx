#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "engine/scripting/luau_runtime.hxx"

namespace {
    using namespace york::engine;

    void check(const bool condition, const std::string &message) {
        if (!condition)
            throw std::runtime_error(message);
    }

    // Scripted debugger: each pause runs the next handler in order.
    class ScriptedHost final : public LuauDebugHost {
    public:
        ScriptedHost(LuauRuntime &runtime) : runtime_{runtime} {}

        LuauResume paused(const LuauPause &pause) override {
            pauses.push_back(pause);
            check(next_ < steps_.size(), "unexpected extra pause at line " +
                  std::to_string(pause.frames.empty() ? -1 : pause.frames.front().line));
            return steps_[next_++](pause, runtime_);
        }

        void expect(std::function<LuauResume(const LuauPause &, LuauRuntime &)> step) {
            steps_.push_back(std::move(step));
        }

        [[nodiscard]] bool finished() const { return next_ == steps_.size(); }

        std::vector<LuauPause> pauses;

    private:
        LuauRuntime &runtime_;
        std::vector<std::function<LuauResume(const LuauPause &, LuauRuntime &)>> steps_;
        std::size_t next_{};
    };

    const LuauVariable *local(const LuauStackFrame &frame, const std::string &name) {
        for (const LuauVariable &variable : frame.locals)
            if (variable.name == name)
                return &variable;
        return nullptr;
    }

    constexpr const char *kScript =
        "local function add(a, b)\n"   // 1
        "    local sum = a + b\n"      // 2
        "    return sum\n"             // 3
        "end\n"                        // 4
        "local total = 0\n"            // 5
        "local config = {speed = 4}\n" // 6
        "for i = 1, 3 do\n"            // 7
        "    total = add(total, i)\n"  // 8
        "end\n"                        // 9
        "print(total)\n";              // 10
}

int main() {
    try {
        // ---- breakpoints, locals, evaluate, step over, step out --------------
        {
            LuauRuntime runtime;
            std::vector<std::string> printed;
            runtime.setPrintHandler([&](std::string_view line) { printed.emplace_back(line); });
            ScriptedHost host{runtime};
            runtime.setDebugHost(&host);
            runtime.setBreakpoints("main.luau", {2});

            host.expect([](const LuauPause &pause, LuauRuntime &rt) {
                check(pause.reason == LuauPauseReason::Breakpoint, "first pause should be the breakpoint");
                check(pause.frames.size() >= 2, "expected add() and the main chunk on the stack");
                const LuauStackFrame &inner = pause.frames.front();
                check(inner.source == "main.luau" && inner.line == 2, "paused at main.luau:2");
                check(inner.function == "add", "innermost frame is add, got " + inner.function);
                const LuauVariable *a = local(inner, "a");
                const LuauVariable *b = local(inner, "b");
                check(a && a->value == "0" && b && b->value == "1", "locals a=0 b=1");
                const LuauVariable *config = local(pause.frames[1], "config");
                check(config && config->type == "table" && config->children.size() == 1 &&
                      config->children.front().name == "speed" && config->children.front().value == "4",
                      "table locals expand one level");
                check(rt.evaluate("a + b * 10", 0) == "10", "evaluate in the paused frame");
                check(rt.evaluate("total", 1) == "0", "evaluate in the caller frame");
                check(rt.evaluate("math.max(a, 7)", 0) == "7", "globals visible to evaluate");
                check(rt.evaluate("nope(", 0).rfind("error:", 0) == 0, "syntax errors are reported");
                check(rt.evaluate("error('x')", 0).rfind("error:", 0) == 0, "runtime errors are reported");
                return LuauResume::StepOver;
            });
            host.expect([](const LuauPause &pause, LuauRuntime &) {
                check(pause.reason == LuauPauseReason::Step, "step over pauses as a step");
                check(pause.frames.front().line == 3 && pause.frames.front().function == "add",
                      "step over moves to line 3, got " + std::to_string(pause.frames.front().line));
                check(local(pause.frames.front(), "sum") && local(pause.frames.front(), "sum")->value == "1",
                      "sum is computed after stepping over");
                return LuauResume::StepOut;
            });
            host.expect([](const LuauPause &pause, LuauRuntime &) {
                check(pause.reason == LuauPauseReason::Step, "step out pauses as a step");
                check(pause.frames.size() == 1 && pause.frames.front().line == 8,
                      "step out returns to the caller at line 8");
                return LuauResume::Continue;
            });
            // Second and third loop iterations hit the breakpoint again.
            host.expect([](const LuauPause &pause, LuauRuntime &) {
                check(pause.reason == LuauPauseReason::Breakpoint && local(pause.frames.front(), "b")->value == "2",
                      "second iteration");
                return LuauResume::Continue;
            });
            host.expect([](const LuauPause &pause, LuauRuntime &rt) {
                check(local(pause.frames.front(), "b")->value == "3", "third iteration");
                // Removing the breakpoint applies to the already loaded chunk.
                rt.setBreakpoints("main.luau", {});
                return LuauResume::Continue;
            });

            const std::string error = runtime.execute(kScript, "main.luau");
            check(error.empty(), "script failed: " + error);
            check(host.finished(), "not every expected pause happened (" + std::to_string(host.pauses.size()) + ")");
            check(printed.size() == 1 && printed.front() == "6", "print goes to the handler");
        }

        // ---- break on error keeps the stack -----------------------------------
        {
            LuauRuntime runtime;
            ScriptedHost host{runtime};
            runtime.setDebugHost(&host);
            runtime.setBreakOnError(true);
            host.expect([](const LuauPause &pause, LuauRuntime &rt) {
                check(pause.reason == LuauPauseReason::Error, "error pause");
                check(pause.message.find("boom") != std::string::npos, "error message: " + pause.message);
                check(!pause.frames.empty() && pause.frames.front().function == "explode" &&
                      pause.frames.front().line == 3, "stack is intact at the error");
                check(rt.evaluate("depth", 0) == "7", "locals readable at the error");
                return LuauResume::Continue;
            });
            const std::string error = runtime.execute(
                "local function explode()\n"
                "    local depth = 7\n"
                "    error('boom')\n"
                "end\n"
                "explode()\n", "crash.luau");
            check(error.find("boom") != std::string::npos, "the error still reaches the host");
            check(host.finished(), "error pause missing");
        }

        // ---- pause request stops a running loop --------------------------------
        {
            LuauRuntime runtime;
            ScriptedHost host{runtime};
            runtime.setDebugHost(&host);
            host.expect([](const LuauPause &pause, LuauRuntime &rt) {
                check(pause.reason == LuauPauseReason::PauseRequest, "pause request");
                check(!pause.frames.empty() && pause.frames.front().source == "loop.luau", "paused inside the loop");
                (void) rt;
                return LuauResume::Continue;
            });
            runtime.requestPause();
            const std::string error = runtime.execute(
                "local n = 0\n"
                "for i = 1, 200000 do n += i end\n", "loop.luau");
            check(error.empty(), "loop failed: " + error);
            check(host.finished(), "pause request was never honoured");
        }

        // ---- no debugger: breakpoints are inert ---------------------------------
        {
            LuauRuntime runtime;
            runtime.setBreakpoints("main.luau", {2});
            check(runtime.execute(kScript, "main.luau").empty(), "breakpoints without a host must not stop");
        }
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cout << "luau debugger ok\n";
    return 0;
}
