#ifndef YORK_ENGINE_SCRIPTING_LOADING_BRIDGE_HXX
#define YORK_ENGINE_SCRIPTING_LOADING_BRIDGE_HXX

#include <memory>
#include <string>
#include <vector>

#include "engine/scripting/detail/script_signal.hxx"

struct lua_State;

namespace york::engine {
    class LoadingService;

    // game.Loading: the engine's loading state for scripts.
    class LoadingBridge {
    public:
        LoadingBridge(lua_State *state, LoadingService &service, scripting::detail::InvokeCallback invoke);
        ~LoadingBridge();
        LoadingBridge(const LoadingBridge &) = delete;
        LoadingBridge &operator=(const LoadingBridge &) = delete;
        void install();
        [[nodiscard]] std::vector<std::string> takeDiagnostics();
    private:
        class Impl;
        std::unique_ptr<Impl> impl_;
    };
}

#endif // YORK_ENGINE_SCRIPTING_LOADING_BRIDGE_HXX
