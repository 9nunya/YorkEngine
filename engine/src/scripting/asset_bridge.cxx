#include "engine/scripting/detail/asset_bridge.hxx"

#include <list>
#include <map>
#include <utility>

#include "engine/assets/asset_service.hxx"
#include "engine/scripting/detail/task_scheduler.hxx"
#include "lua.h"
#include "lualib.h"

namespace york::engine {
    using scripting::detail::dispatchSignal;
    using scripting::detail::pushSignal;
    using scripting::detail::Signal;

    class AssetBridge::Impl {
    public:
        // One Lua LoadHandle: the load, its Completed signal, and the tasks parked in Wait().
        struct Handle {
            Impl *owner{};
            std::shared_ptr<AssetLoad> load;
            std::shared_ptr<Signal> completed;
            std::vector<lua_State *> waiters;
            bool announced{false};
        };

        Impl(lua_State *s, AssetService &a, scripting::detail::InvokeCallback i, scripting::detail::TaskScheduler &t)
            : state{s}, service{a}, invoke{std::move(i)}, tasks{t},
              loaded{std::make_shared<Signal>(s)}, failed{std::make_shared<Signal>(s)} {}

        lua_State *state;
        AssetService &service;
        scripting::detail::InvokeCallback invoke;
        scripting::detail::TaskScheduler &tasks;
        std::shared_ptr<Signal> loaded, failed;
        std::list<Handle> handles;
        std::vector<std::string> diagnostics;
        Event<const std::shared_ptr<AssetLoad> &>::Connection completedLink;
        Event<const AssetEvent &>::Connection settledLink;
        Event<const std::string &>::Connection warningLink;

        static Impl &from(lua_State *L) { return *static_cast<Impl *>(lua_touserdata(L, lua_upvalueindex(1))); }
        static Handle &handleFrom(lua_State *L) { return *static_cast<Handle *>(lua_touserdata(L, lua_upvalueindex(1))); }

        template<class F> void member(lua_State *L, const char *key, F function) {
            lua_pushlightuserdata(L, this);
            lua_pushcclosure(L, function, key, 1);
            lua_setfield(L, -2, key);
        }
        template<class F> static void handleMember(lua_State *L, Handle *handle, const char *key, F function) {
            lua_pushlightuserdata(L, handle);
            lua_pushcclosure(L, function, key, 1);
            lua_setfield(L, -2, key);
        }

        static std::vector<std::string> idsAt(lua_State *L, int index) {
            std::vector<std::string> ids;
            if (lua_isstring(L, index)) {
                ids.emplace_back(lua_tostring(L, index));
            } else if (lua_istable(L, index)) {
                const int count = lua_objlen(L, index);
                for (int i = 1; i <= count; ++i) {
                    lua_rawgeti(L, index, i);
                    if (!lua_isstring(L, -1)) luaL_error(L, "asset IDs must be strings");
                    ids.emplace_back(lua_tostring(L, -1));
                    lua_pop(L, 1);
                }
            } else {
                luaL_error(L, "expected an asset ID or a list of asset IDs");
            }
            return ids;
        }

        void pushInfo(lua_State *L, const AssetInfo &info) {
            lua_createtable(L, 0, 6);
            const auto text = [&](const char *key, std::string_view value) {
                lua_pushlstring(L, value.data(), value.size());
                lua_setfield(L, -2, key);
            };
            text("Id", info.id);
            text("Kind", assetKindName(info.kind));
            text("Status", assetStateName(info.state));
            lua_pushnumber(L, static_cast<double>(info.memory.cpuBytes)); lua_setfield(L, -2, "CpuBytes");
            lua_pushnumber(L, static_cast<double>(info.memory.gpuBytes)); lua_setfield(L, -2, "GpuBytes");
            lua_pushnumber(L, static_cast<double>(info.sourceBytes)); lua_setfield(L, -2, "SourceBytes");
            if (!info.error.empty()) text("Error", info.error);
        }

        // ---- LoadHandle ------------------------------------------------------------------------
        static bool succeeded(const Handle &h) {
            const AssetLoadProgress p = h.owner->service.progress(*h.load);
            return p.failed == 0;
        }

        void pushHandle(lua_State *L, Handle &handle) {
            lua_newtable(L);
            handleMember(L, &handle, "GetProgress", [](lua_State *S) {
                Handle &h = handleFrom(S);
                lua_pushnumber(S, h.owner->service.progress(*h.load).fraction);
                return 1;
            });
            handleMember(L, &handle, "GetLoaded", [](lua_State *S) {
                Handle &h = handleFrom(S);
                lua_pushnumber(S, static_cast<double>(h.owner->service.progress(*h.load).loaded));
                return 1;
            });
            handleMember(L, &handle, "GetFailed", [](lua_State *S) {
                Handle &h = handleFrom(S);
                lua_pushnumber(S, static_cast<double>(h.owner->service.progress(*h.load).failed));
                return 1;
            });
            handleMember(L, &handle, "GetTotal", [](lua_State *S) {
                Handle &h = handleFrom(S);
                lua_pushnumber(S, static_cast<double>(h.load->ids.size()));
                return 1;
            });
            handleMember(L, &handle, "IsDone", [](lua_State *S) {
                Handle &h = handleFrom(S);
                lua_pushboolean(S, h.owner->service.progress(*h.load).done());
                return 1;
            });
            // Wait() holds the calling task until every asset has loaded or failed; true if all loaded.
            handleMember(L, &handle, "Wait", [](lua_State *S) {
                Handle &h = handleFrom(S);
                if (h.owner->service.progress(*h.load).done()) {
                    lua_pushboolean(S, succeeded(h));
                    return 1;
                }
                lua_pushthread(S);
                lua_State *self = lua_tothread(S, -1);
                lua_pop(S, 1);
                if (!h.owner->tasks.park(self))
                    luaL_error(S, "Wait must run in a task thread: wrap the call in task.spawn");
                h.waiters.push_back(self);
                return lua_yield(S, 0);
            });
            handleMember(L, &handle, "Cancel", [](lua_State *S) {
                handleFrom(S).load->cancelled = true;   // stops being announced; queued decodes still finish
                return 0;
            });
            pushSignal(L, handle.completed);
            lua_setfield(L, -2, "Completed");
            lua_setreadonly(L, -1, true);
        }

        void announce(Handle &handle) {
            if (handle.announced)
                return;
            handle.announced = true;
            const bool ok = succeeded(handle);
            if (!handle.load->cancelled)
                dispatchSignal(*handle.completed, invoke, [ok](lua_State *S) { lua_pushboolean(S, ok); return 1; }, diagnostics);
            for (lua_State *waiter : std::exchange(handle.waiters, {}))
                tasks.wake(waiter, [ok](lua_State *T) { lua_pushboolean(T, ok); return 1; });
        }

        Handle &newHandle(std::shared_ptr<AssetLoad> load) {
            Handle &handle = handles.emplace_back();
            handle.owner = this;
            handle.load = std::move(load);
            handle.completed = std::make_shared<Signal>(state);
            return handle;
        }

        // ---- the Assets table ------------------------------------------------------------------
        void install() {
            scripting::detail::installSignalMetatables(state);
            completedLink = service.Completed.connect([this](const std::shared_ptr<AssetLoad> &load) {
                for (Handle &handle : handles)
                    if (handle.load == load)
                        announce(handle);
            });
            settledLink = service.Settled.connect([this](const AssetEvent &event) {
                const std::shared_ptr<Signal> &signal = event.ok ? loaded : failed;
                dispatchSignal(*signal, invoke, [&event](lua_State *S) {
                    lua_pushlstring(S, event.id.data(), event.id.size());
                    if (event.ok) return 1;
                    lua_pushlstring(S, event.error.data(), event.error.size());
                    return 2;
                }, diagnostics);
            });

            lua_State *L = state;
            lua_getglobal(L, "game");
            if (!lua_istable(L, -1)) {
                lua_pop(L, 1);
                return;
            }
            lua_newtable(L);
            member(L, "Load", [](lua_State *S) {
                Impl &b = from(S);
                Handle &handle = b.newHandle(b.service.load(idsAt(S, 2)));
                b.pushHandle(S, handle);
                return 1;
            });
            member(L, "CreateGroup", [](lua_State *S) {
                from(S).service.createGroup(luaL_checkstring(S, 2), idsAt(S, 3));
                return 0;
            });
            member(L, "LoadGroup", [](lua_State *S) {
                Impl &b = from(S);
                const char *name = luaL_checkstring(S, 2);
                const auto *ids = b.service.group(name);
                if (ids == nullptr) luaL_error(S, "no asset group named '%s'", name);
                Handle &handle = b.newHandle(b.service.load(*ids));
                b.pushHandle(S, handle);
                return 1;
            });
            member(L, "GetGroups", [](lua_State *S) {
                const auto names = from(S).service.groupNames();
                lua_createtable(S, static_cast<int>(names.size()), 0);
                int index = 1;
                for (const std::string &name : names) {
                    lua_pushlstring(S, name.data(), name.size());
                    lua_rawseti(S, -2, index++);
                }
                return 1;
            });
            member(L, "GetStatus", [](lua_State *S) {
                const std::string_view name = assetStateName(from(S).service.manager().state(luaL_checkstring(S, 2)));
                lua_pushlstring(S, name.data(), name.size());
                return 1;
            });
            member(L, "IsLoaded", [](lua_State *S) {
                lua_pushboolean(S, from(S).service.manager().state(luaL_checkstring(S, 2)) == AssetState::Ready);
                return 1;
            });
            member(L, "Unload", [](lua_State *S) {
                Impl &b = from(S);
                const char *name = luaL_checkstring(S, 2);
                if (const auto *ids = b.service.group(name)) {
                    bool all = true;
                    for (const std::string &id : *ids) all = b.service.unload(id) && all;
                    lua_pushboolean(S, all);
                } else {
                    lua_pushboolean(S, b.service.unload(name));
                }
                return 1;
            });
            member(L, "List", [](lua_State *S) {
                Impl &b = from(S);
                const auto all = b.service.manager().list();
                lua_createtable(S, static_cast<int>(all.size()), 0);
                int index = 1;
                for (const AssetInfo &info : all) {
                    b.pushInfo(S, info);
                    lua_rawseti(S, -2, index++);
                }
                return 1;
            });
            // GetMemory(): totals across loaded assets, and the process. GetMemory(id): one asset.
            member(L, "GetMemory", [](lua_State *S) {
                Impl &b = from(S);
                if (lua_isstring(S, 2)) {
                    const auto info = b.service.manager().info(lua_tostring(S, 2));
                    if (!info) { lua_pushnil(S); return 1; }
                    b.pushInfo(S, *info);
                    return 1;
                }
                const AssetManager::Totals totals = b.service.manager().totals();
                lua_createtable(S, 0, 7);
                const auto number = [&](const char *key, double value) { lua_pushnumber(S, value); lua_setfield(S, -2, key); };
                number("CpuBytes", static_cast<double>(totals.memory.cpuBytes));
                number("GpuBytes", static_cast<double>(totals.memory.gpuBytes));
                number("ProcessBytes", static_cast<double>(b.service.residentBytes()));
                number("Loaded", static_cast<double>(totals.ready));
                number("Pending", static_cast<double>(totals.pending));
                number("Failed", static_cast<double>(totals.failed));
                return 1;
            });
            member(L, "SetBudget", [](lua_State *S) {
                const std::string kind = luaL_checkstring(S, 2);
                if (kind != "Cpu" && kind != "Gpu") luaL_error(S, "budget kind must be \"Cpu\" or \"Gpu\"");
                from(S).service.setBudget(kind == "Gpu", static_cast<std::uint64_t>(std::max(0.0, luaL_checknumber(S, 3))));
                return 0;
            });
            member(L, "GetBudget", [](lua_State *S) {
                const std::string kind = luaL_checkstring(S, 2);
                if (kind != "Cpu" && kind != "Gpu") luaL_error(S, "budget kind must be \"Cpu\" or \"Gpu\"");
                lua_pushnumber(S, static_cast<double>(from(S).service.budget(kind == "Gpu")));
                return 1;
            });
            pushSignal(L, loaded); lua_setfield(L, -2, "AssetLoaded");
            pushSignal(L, failed); lua_setfield(L, -2, "AssetFailed");
            lua_setreadonly(L, -1, true);
            // game.AssetService is the name GetService finds; game.Assets the short one.
            lua_pushvalue(L, -1);
            lua_setfield(L, -3, "AssetService");
            lua_setfield(L, -2, "Assets");
            lua_pop(L, 1);
        }
    };

    AssetBridge::AssetBridge(lua_State *state, AssetService &service, scripting::detail::InvokeCallback invoke,
                             scripting::detail::TaskScheduler &tasks)
        : impl_{std::make_unique<Impl>(state, service, std::move(invoke), tasks)} {}
    AssetBridge::~AssetBridge() {
        impl_->completedLink.disconnect();
        impl_->settledLink.disconnect();
        impl_->warningLink.disconnect();
        scripting::detail::invalidateSignal(*impl_->loaded);
        scripting::detail::invalidateSignal(*impl_->failed);
        for (auto &handle : impl_->handles)
            scripting::detail::invalidateSignal(*handle.completed);
    }
    void AssetBridge::install() { impl_->install(); }
    std::vector<std::string> AssetBridge::takeDiagnostics() { return std::exchange(impl_->diagnostics, {}); }
}
