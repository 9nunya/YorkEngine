#ifndef YORK_ENGINE_SCRIPTING_ASSET_BRIDGE_HXX
#define YORK_ENGINE_SCRIPTING_ASSET_BRIDGE_HXX

#include <memory>
#include <string>
#include <vector>

#include "engine/scripting/detail/script_signal.hxx"

struct lua_State;

namespace york::engine {
    class AssetService;
    namespace scripting::detail { class TaskScheduler; }

    // game.Assets: load, watch, group and unload assets, and read their memory.
    class AssetBridge {
    public:
        AssetBridge(lua_State *state, AssetService &service, scripting::detail::InvokeCallback invoke,
                    scripting::detail::TaskScheduler &tasks);
        ~AssetBridge();
        AssetBridge(const AssetBridge &) = delete;
        AssetBridge &operator=(const AssetBridge &) = delete;
        void install();
        [[nodiscard]] std::vector<std::string> takeDiagnostics();
    private:
        class Impl;
        std::unique_ptr<Impl> impl_;
    };
}

#endif // YORK_ENGINE_SCRIPTING_ASSET_BRIDGE_HXX
