#include "engine/scripting/detail/run_service_bridge.hxx"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "engine/physics/simulation.hxx"
#include "engine/physics/instances/constraints/constraint.hxx"
#include "lua.h"
#include "lualib.h"

namespace york::engine {
    namespace {
        using scripting::detail::dispatchSignal;
        using scripting::detail::invalidateSignal;
        using scripting::detail::pushSignal;
        using scripting::detail::Signal;

        int getService(lua_State *state) {
            luaL_checktype(state, 1, LUA_TTABLE);
            const std::string_view name{luaL_checkstring(state, 2)};
            lua_getglobal(state, "game");
            if (!lua_istable(state, -1)) {
                lua_pop(state, 1);
                luaL_error(state, "game table is unavailable");
            }
            lua_getfield(state, -1, name.data());
            if (!lua_istable(state, -1)) {
                lua_pop(state, 2);
                luaL_error(state, "unknown service: %s", name.data());
            }
            lua_remove(state, -2);
            return 1;
        }
    }

    class RunServiceBridge::Impl {
    public:
        Impl(lua_State *state, physics::Simulation *simulation, Invoke invoke)
            : state{state}, invoke{std::move(invoke)}, pre{std::make_shared<Signal>(state)},
              post{std::make_shared<Signal>(state)}, heartbeatSignal{std::make_shared<Signal>(state)} {
            if (simulation) {
                before = simulation->PreSimulation.connect([this](float delta) { dispatch(*pre, delta); });
                after = simulation->PostSimulation.connect([this](float delta) { dispatch(*post, delta); });
            }
        }

        struct BrokenSignal {
            Constraint *owner{};
            std::shared_ptr<Signal> signal;
            Event<>::Connection broken;
            Event<Instance *>::Connection destroying;
        };

        ~Impl() {
            before.disconnect();
            after.disconnect();
            for (auto &entry : brokenSignals) {
                entry.broken.disconnect();
                entry.destroying.disconnect();
                invalidateSignal(*entry.signal);
            }
            for (const auto &signal : {pre, post, heartbeatSignal}) invalidateSignal(*signal);
        }

        void dispatch(Signal &signal, std::optional<float> delta) {
            scripting::detail::PushArguments arguments;
            if (delta) {
                const float value = *delta;
                arguments = [value](lua_State *thread) {
                    lua_pushnumber(thread, value);
                    return 1;
                };
            }
            dispatchSignal(signal, invoke, arguments, diagnostics);
        }

        void pushBroken(lua_State *thread, Constraint &constraint) {
            // Dead owners are removed on the next lookup, so reusing a native
            // address cannot resurrect a signal for a different Instance.
            std::erase_if(brokenSignals, [](const BrokenSignal &entry) { return !entry.signal->alive; });
            for (const auto &entry : brokenSignals) {
                if (entry.owner == &constraint) {
                    pushSignal(thread, entry.signal);
                    return;
                }
            }
            auto signal = std::make_shared<Signal>(state);
            BrokenSignal entry;
            entry.owner = &constraint;
            entry.signal = signal;
            entry.broken = constraint.Broken.connect([this, signal] { dispatch(*signal, std::nullopt); });
            entry.destroying = constraint.Destroying.connect([this, signal](Instance *) { invalidateSignal(*signal); });
            brokenSignals.push_back(std::move(entry));
            pushSignal(thread, signal);
        }

        void install() {
            scripting::detail::installSignalMetatables(state);
            lua_newtable(state);
            pushSignal(state, pre);
            lua_setfield(state, -2, "PreSimulation");
            pushSignal(state, post);
            lua_setfield(state, -2, "PostSimulation");
            pushSignal(state, heartbeatSignal);
            lua_setfield(state, -2, "Heartbeat");
            lua_setreadonly(state, -1, true);
            lua_getglobal(state, "game");
            lua_pushvalue(state, -2);
            lua_setfield(state, -2, "RunService");
            lua_pushcfunction(state, getService, "GetService");
            lua_setfield(state, -2, "GetService");
            lua_pop(state, 2);
        }

        lua_State *state;
        Invoke invoke;
        std::shared_ptr<Signal> pre;
        std::shared_ptr<Signal> post;
        std::shared_ptr<Signal> heartbeatSignal;
        std::vector<BrokenSignal> brokenSignals;
        Event<float>::Connection before;
        Event<float>::Connection after;
        std::vector<std::string> diagnostics;
    };

    RunServiceBridge::RunServiceBridge(lua_State *state, physics::Simulation *simulation, Invoke invoke)
        : impl_{std::make_unique<Impl>(state, simulation, std::move(invoke))} {}
    RunServiceBridge::~RunServiceBridge() = default;
    void RunServiceBridge::install() { impl_->install(); }
    void RunServiceBridge::heartbeat(float deltaSeconds) { impl_->dispatch(*impl_->heartbeatSignal, deltaSeconds); }
    void RunServiceBridge::pushBroken(lua_State *thread, Constraint &constraint) { impl_->pushBroken(thread, constraint); }
    std::vector<std::string> RunServiceBridge::takeDiagnostics() { return std::exchange(impl_->diagnostics, {}); }
}
