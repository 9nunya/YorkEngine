#include "engine/scripting/detail/loading_bridge.hxx"

#include <utility>

#include "engine/core/event.hxx"
#include "engine/core/loading_service.hxx"
#include "lua.h"
#include "lualib.h"
#include "platform/boot_timeline.hxx"

namespace york::engine {
    using scripting::detail::dispatchSignal;
    using scripting::detail::pushSignal;
    using scripting::detail::Signal;

    class LoadingBridge::Impl {
    public:
        Impl(lua_State *s, LoadingService &l, scripting::detail::InvokeCallback i)
            : state{s}, service{l}, invoke{std::move(i)},
              phaseChanged{std::make_shared<Signal>(s)}, ready{std::make_shared<Signal>(s)},
              sceneLoaded{std::make_shared<Signal>(s)} {}

        lua_State *state;
        LoadingService &service;
        scripting::detail::InvokeCallback invoke;
        std::shared_ptr<Signal> phaseChanged, ready, sceneLoaded;
        std::vector<std::string> diagnostics;
        Event<LoadingService::Phase>::Connection phaseLink;
        Event<>::Connection readyLink;
        Event<const std::string &>::Connection sceneLink;

        static Impl &from(lua_State *L) { return *static_cast<Impl *>(lua_touserdata(L, lua_upvalueindex(1))); }

        template<class F> void member(lua_State *L, const char *key, F function) {
            lua_pushlightuserdata(L, this);
            lua_pushcclosure(L, function, key, 1);
            lua_setfield(L, -2, key);
        }

        void install() {
            installSignalMetatablesOnce();
            phaseLink = service.PhaseChanged.connect([this](LoadingService::Phase phase) {
                const std::string_view name = LoadingService::name(phase);
                dispatchSignal(*phaseChanged, invoke, [name](lua_State *L) {
                    lua_pushlstring(L, name.data(), name.size());
                    return 1;
                }, diagnostics);
            });
            readyLink = service.Ready.connect([this] {
                dispatchSignal(*ready, invoke, [](lua_State *) { return 0; }, diagnostics);
            });

            sceneLink = service.SceneLoaded.connect([this](const std::string &name) {
                dispatchSignal(*sceneLoaded, invoke, [name](lua_State *L) {
                    lua_pushlstring(L, name.data(), name.size());
                    return 1;
                }, diagnostics);
            });

            lua_State *L = state;
            lua_getglobal(L, "game");
            if (!lua_istable(L, -1)) {
                lua_pop(L, 1);
                return;
            }
            lua_newtable(L);
            member(L, "GetPhase", [](lua_State *S) {
                const std::string_view name = LoadingService::name(from(S).service.phase());
                lua_pushlstring(S, name.data(), name.size());
                return 1;
            });
            member(L, "GetStage", [](lua_State *S) {
                const std::string stage = from(S).service.stage();
                lua_pushlstring(S, stage.data(), stage.size());
                return 1;
            });
            member(L, "GetProgress", [](lua_State *S) {
                lua_pushnumber(S, from(S).service.progress());
                return 1;
            });
            // Everything at once, for a loading screen to show: the engine's phase, and each asset
            // that has been asked for, by number and by size, with what is being worked on now.
            member(L, "GetDetails", [](lua_State *S) {
                const LoadingService &loading = from(S).service;
                const AssetLoading assets = loading.assets();
                const auto text = [S](const char *key, const std::string_view value) {
                    lua_pushlstring(S, value.data(), value.size());
                    lua_setfield(S, -2, key);
                };
                const auto number = [S](const char *key, const double value) {
                    lua_pushnumber(S, value);
                    lua_setfield(S, -2, key);
                };
                lua_createtable(S, 0, 11);
                text("Phase", LoadingService::name(loading.phase()));
                text("Stage", loading.stage());
                number("Elapsed", platform::boot::elapsedMilliseconds() / 1000.0);
                number("Progress", assets.fraction);
                number("Total", static_cast<double>(assets.total));
                number("Loaded", static_cast<double>(assets.ready));
                number("Failed", static_cast<double>(assets.failed));
                number("Pending", static_cast<double>(assets.pending));
                number("BytesTotal", static_cast<double>(assets.bytesTotal));
                number("BytesLoaded", static_cast<double>(assets.bytesDone));
                lua_createtable(S, static_cast<int>(assets.current.size()), 0);
                int index = 1;
                for (const AssetInfo &asset : assets.current) {
                    lua_createtable(S, 0, 6);
                    text("Id", asset.id);
                    text("Name", asset.name);
                    text("Kind", assetKindName(asset.kind));
                    text("Step", asset.step);
                    number("Progress", asset.state == AssetState::Decoded ? 1.0 : asset.progress);
                    number("Bytes", static_cast<double>(asset.sourceBytes));
                    lua_rawseti(S, -2, index++);
                }
                lua_setfield(S, -2, "Current");
                return 1;
            });
            member(L, "IsReady", [](lua_State *S) {
                lua_pushboolean(S, from(S).service.ready());
                return 1;
            });
            member(L, "IsSceneLoading", [](lua_State *S) {
                lua_pushboolean(S, from(S).service.sceneLoading());
                return 1;
            });
            // 0..1 over the assets the scene being loaded still needs.
            member(L, "GetSceneProgress", [](lua_State *S) {
                lua_pushnumber(S, from(S).service.sceneProgress());
                return 1;
            });
            // Seconds since the process started.
            member(L, "GetElapsed", [](lua_State *S) {
                lua_pushnumber(S, platform::boot::elapsedMilliseconds() / 1000.0);
                return 1;
            });
            // Every stage the engine has marked so far: { { Name = string, Time = seconds } }.
            member(L, "GetTimeline", [](lua_State *S) {
                const auto marks = platform::boot::marks();
                lua_createtable(S, static_cast<int>(marks.size()), 0);
                int index = 1;
                for (const platform::boot::Mark &mark : marks) {
                    lua_createtable(S, 0, 2);
                    lua_pushlstring(S, mark.name.data(), mark.name.size());
                    lua_setfield(S, -2, "Name");
                    lua_pushnumber(S, mark.milliseconds / 1000.0);
                    lua_setfield(S, -2, "Time");
                    lua_rawseti(S, -2, index++);
                }
                return 1;
            });
            pushSignal(L, phaseChanged); lua_setfield(L, -2, "PhaseChanged");
            pushSignal(L, ready); lua_setfield(L, -2, "Ready");
            pushSignal(L, sceneLoaded); lua_setfield(L, -2, "SceneLoaded");
            lua_setreadonly(L, -1, true);
            // game.LoadingService is the name GetService finds; game.Loading the short one.
            lua_pushvalue(L, -1);
            lua_setfield(L, -3, "LoadingService");
            lua_setfield(L, -2, "Loading");
            lua_pop(L, 1);
        }

        void installSignalMetatablesOnce() { scripting::detail::installSignalMetatables(state); }
    };

    LoadingBridge::LoadingBridge(lua_State *state, LoadingService &service, scripting::detail::InvokeCallback invoke)
        : impl_{std::make_unique<Impl>(state, service, std::move(invoke))} {}
    LoadingBridge::~LoadingBridge() {
        impl_->phaseLink.disconnect();
        impl_->readyLink.disconnect();
        impl_->sceneLink.disconnect();
        scripting::detail::invalidateSignal(*impl_->sceneLoaded);
        scripting::detail::invalidateSignal(*impl_->phaseChanged);
        scripting::detail::invalidateSignal(*impl_->ready);
    }
    void LoadingBridge::install() { impl_->install(); }
    std::vector<std::string> LoadingBridge::takeDiagnostics() { return std::exchange(impl_->diagnostics, {}); }
}
