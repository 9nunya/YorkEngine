#include "engine/scripting/detail/run_service_bridge.hxx"

#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "engine/fluid/fluid_instance.hxx"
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
            : state{state}, simulation{simulation}, invoke{std::move(invoke)}, pre{std::make_shared<Signal>(state)},
              post{std::make_shared<Signal>(state)}, heartbeatSignal{std::make_shared<Signal>(state)},
              preRenderSignal{std::make_shared<Signal>(state)} {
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

        struct ImpactedSignal {
            FluidInstance *owner{};
            std::shared_ptr<Signal> signal;
            Event<const FluidImpact &>::Connection impacted;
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
            for (auto &entry : impactedSignals) {
                entry.impacted.disconnect();
                entry.destroying.disconnect();
                invalidateSignal(*entry.signal);
            }
            for (const auto &signal : {pre, post, heartbeatSignal, preRenderSignal}) invalidateSignal(*signal);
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

        void pushImpacted(lua_State *thread, FluidInstance &fluid, PushInstance pushInstance) {
            std::erase_if(impactedSignals, [](const ImpactedSignal &entry) { return !entry.signal->alive; });
            for (const auto &entry : impactedSignals) {
                if (entry.owner == &fluid) {
                    pushSignal(thread, entry.signal);
                    return;
                }
            }
            auto signal = std::make_shared<Signal>(state);
            ImpactedSignal entry;
            entry.owner = &fluid;
            entry.signal = signal;
            entry.impacted = fluid.Impacted.connect([this, signal, push = std::move(pushInstance)](const FluidImpact &impact) {
                const scripting::detail::PushArguments arguments = [&impact, &push](lua_State *target) {
                    lua_pushvector(target, impact.position.x, impact.position.y, impact.position.z);
                    lua_pushvector(target, impact.normal.x, impact.normal.y, impact.normal.z);
                    lua_pushnumber(target, impact.speed);
                    lua_pushnumber(target, impact.volume);
                    push(target, impact.hit);
                    return 5;
                };
                dispatchSignal(*signal, invoke, arguments, diagnostics);
            });
            entry.destroying = fluid.Destroying.connect([signal](Instance *) { invalidateSignal(*signal); });
            impactedSignals.push_back(std::move(entry));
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
            // After Animators pose the frame, before it is rendered: the hook
            // for foot IK and other procedural pose corrections.
            pushSignal(state, preRenderSignal);
            lua_setfield(state, -2, "PreRender");
            // RunService:SetTimeScale(scale) / RunService:GetTimeScale(): game
            // speed, simulated seconds per real second.
            lua_pushlightuserdata(state, simulation);
            lua_pushcclosure(state, setTimeScale, "SetTimeScale", 1);
            lua_setfield(state, -2, "SetTimeScale");
            lua_pushlightuserdata(state, simulation);
            lua_pushcclosure(state, getTimeScale, "GetTimeScale", 1);
            lua_setfield(state, -2, "GetTimeScale");
            lua_setreadonly(state, -1, true);
            lua_getglobal(state, "game");
            lua_pushvalue(state, -2);
            lua_setfield(state, -2, "RunService");
            lua_pushcfunction(state, getService, "GetService");
            lua_setfield(state, -2, "GetService");
            lua_pop(state, 2);
        }

        static int setTimeScale(lua_State *thread) {
            auto *sim = static_cast<physics::Simulation *>(lua_tolightuserdata(thread, lua_upvalueindex(1)));
            // Called with a colon, the RunService table is argument 1.
            const int arg = lua_istable(thread, 1) ? 2 : 1;
            const double scale = luaL_checknumber(thread, arg);
            if (!std::isfinite(scale) || scale < 0.0 || scale > 16.0)
                luaL_error(thread, "time scale must be between 0 and 16");
            if (sim) sim->setTimeScale(static_cast<float>(scale));
            return 0;
        }

        static int getTimeScale(lua_State *thread) {
            auto *sim = static_cast<physics::Simulation *>(lua_tolightuserdata(thread, lua_upvalueindex(1)));
            lua_pushnumber(thread, sim ? sim->timeScale() : 1.0);
            return 1;
        }

        lua_State *state;
        physics::Simulation *simulation;
        Invoke invoke;
        std::shared_ptr<Signal> pre;
        std::shared_ptr<Signal> post;
        std::shared_ptr<Signal> heartbeatSignal;
        std::shared_ptr<Signal> preRenderSignal;
        std::vector<BrokenSignal> brokenSignals;
        std::vector<ImpactedSignal> impactedSignals;
        Event<float>::Connection before;
        Event<float>::Connection after;
        std::vector<std::string> diagnostics;
    };

    RunServiceBridge::RunServiceBridge(lua_State *state, physics::Simulation *simulation, Invoke invoke)
        : impl_{std::make_unique<Impl>(state, simulation, std::move(invoke))} {}
    RunServiceBridge::~RunServiceBridge() = default;
    void RunServiceBridge::install() { impl_->install(); }
    void RunServiceBridge::heartbeat(float deltaSeconds) { impl_->dispatch(*impl_->heartbeatSignal, deltaSeconds); }
    void RunServiceBridge::preRender(float deltaSeconds) { impl_->dispatch(*impl_->preRenderSignal, deltaSeconds); }
    void RunServiceBridge::pushBroken(lua_State *thread, Constraint &constraint) { impl_->pushBroken(thread, constraint); }
    void RunServiceBridge::pushImpacted(lua_State *thread, FluidInstance &fluid, PushInstance pushInstance) {
        impl_->pushImpacted(thread, fluid, std::move(pushInstance));
    }
    std::vector<std::string> RunServiceBridge::takeDiagnostics() { return std::exchange(impl_->diagnostics, {}); }
}
