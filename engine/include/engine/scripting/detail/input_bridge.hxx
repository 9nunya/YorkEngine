#ifndef YORK_ENGINE_SCRIPTING_INPUT_BRIDGE_HXX
#define YORK_ENGINE_SCRIPTING_INPUT_BRIDGE_HXX

#include <memory>
#include <string>
#include <vector>

#include "engine/scripting/detail/script_signal.hxx"

struct lua_State;

namespace york::engine {
    class InputService;

    class InputServiceBridge {
    public:
        using Invoke = scripting::detail::InvokeCallback;
        InputServiceBridge(lua_State *state, InputService &service, Invoke invoke);
        ~InputServiceBridge();
        InputServiceBridge(const InputServiceBridge &) = delete;
        InputServiceBridge &operator=(const InputServiceBridge &) = delete;
        void install();
        [[nodiscard]] std::vector<std::string> takeDiagnostics();
    private:
        class Impl;
        std::unique_ptr<Impl> impl_;
    };
}

#endif // YORK_ENGINE_SCRIPTING_INPUT_BRIDGE_HXX
