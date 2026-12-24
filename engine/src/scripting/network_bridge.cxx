#include "engine/scripting/detail/network_bridge.hxx"

#include <cmath>
#include <map>
#include <utility>

#include "engine/net/network_service.hxx"
#include "engine/net/replicator.hxx"
#include "engine/scripting/detail/task_scheduler.hxx"
#include "engine/scripting/detail/value_bridge.hxx"
#include "lua.h"
#include "lualib.h"

namespace york::engine {
    using namespace net;
    using scripting::detail::dispatchSignal;
    using scripting::detail::PushArguments;
    using scripting::detail::Signal;
    using scripting::detail::pushSignal;

    class NetworkBridge::Impl {
    public:
        Impl(lua_State *s, NetworkService &n, Invoke i, InvokeReading r, scripting::detail::TaskScheduler &t, InstanceAccess a)
            : state{s}, net{n}, invoke{std::move(i)}, invokeReading{std::move(r)}, tasks{t}, instances{std::move(a)},
              playerAdded{std::make_shared<Signal>(s)}, playerRemoving{std::make_shared<Signal>(s)},
              disconnected{std::make_shared<Signal>(s)}, connected{std::make_shared<Signal>(s)},
              connectFailed{std::make_shared<Signal>(s)} {}

        lua_State *state;
        NetworkService &net;
        Invoke invoke;
        InvokeReading invokeReading;
        scripting::detail::TaskScheduler &tasks;
        InstanceAccess instances;
        std::vector<std::shared_ptr<NetType>> types;
        std::vector<std::string> diagnostics;
        std::map<std::string, std::shared_ptr<Signal>> signals;   // packet name -> OnServerEvent / OnClientEvent
        std::map<std::string, int> handlers;                      // packet name -> registry ref of OnServer/ClientInvoke
        std::map<PeerId, int> playerRefs;
        std::shared_ptr<Signal> playerAdded, playerRemoving, disconnected, connected, connectFailed;
        NetworkService::Config none;
        Event<PeerId, std::string>::Connection addedLink, removingLink;
        Event<std::string, bool>::Connection disconnectedLink;
        Event<>::Connection connectedLink;
        Event<std::string>::Connection connectFailedLink;

        static Impl &from(lua_State *L) { return *static_cast<Impl *>(lua_touserdata(L, lua_upvalueindex(1))); }

        // ---- schema types ------------------------------------------------------------
        int newType(lua_State *L, NetType t) {
            types.push_back(std::make_shared<NetType>(std::move(t)));
            lua_createtable(L, 0, 1);
            lua_pushinteger(L, static_cast<int>(types.size() - 1));
            lua_setfield(L, -2, "__net");
            lua_setreadonly(L, -1, true);
            return 1;
        }
        const NetType *typeAt(lua_State *L, int index) {
            if (!lua_istable(L, index)) return nullptr;
            lua_getfield(L, index, "__net");
            const int handle = lua_isnumber(L, -1) ? static_cast<int>(lua_tonumber(L, -1)) : -1;
            lua_pop(L, 1);
            return handle >= 0 && static_cast<std::size_t>(handle) < types.size() ? types[static_cast<std::size_t>(handle)].get() : nullptr;
        }
        std::shared_ptr<NetType> sharedTypeAt(lua_State *L, int index) {
            if (typeAt(L, index) == nullptr) luaL_error(L, "expected a Net type (Net.Int, Net.String, ...)");
            lua_getfield(L, index, "__net");
            const auto handle = static_cast<std::size_t>(lua_tonumber(L, -1));
            lua_pop(L, 1);
            return types[handle];
        }

        // ---- Luau <-> NetValue, directed by the declared type ------------------------------
        bool toValue(lua_State *L, int index, const NetType &t, NetValue &out, std::string &err, int depth = 0) {
            index = lua_absindex(L, index);
            if (depth > 8) { err = "value nests too deeply"; return false; }
            using K = NetType::Kind;
            switch (t.kind) {
                case K::Bool:
                    if (!lua_isboolean(L, index)) { err = "expected a boolean"; return false; }
                    out = NetValue::boolean(lua_toboolean(L, index) != 0);
                    return true;
                case K::Int: {
                    if (lua_type(L, index) != LUA_TNUMBER) { err = "expected an integer"; return false; }
                    const double d = lua_tonumber(L, index);
                    if (!std::isfinite(d) || d != std::floor(d) || std::fabs(d) > 9007199254740992.0) { err = "expected a whole number"; return false; }
                    out = NetValue::integer(static_cast<std::int64_t>(d));
                    return true;
                }
                case K::Float:
                    if (lua_type(L, index) != LUA_TNUMBER) { err = "expected a number"; return false; }
                    out = NetValue::number(lua_tonumber(L, index));
                    return true;
                case K::String: case K::Bytes: {
                    if (lua_type(L, index) != LUA_TSTRING) { err = "expected a string"; return false; }
                    size_t n = 0; const char *p = lua_tolstring(L, index, &n);
                    out = NetValue::text(std::string{p, n});
                    return true;
                }
                case K::Vec3: {
                    const float *v = lua_tovector(L, index);
                    if (v == nullptr) { err = "expected a vector"; return false; }
                    out = NetValue::vec3({v[0], v[1], v[2]});
                    return true;
                }
                case K::Color:
                    if (lua_touserdatatagged(L, index, scripting::detail::Color3Userdata) == nullptr) { err = "expected a Color3"; return false; }
                    out = NetValue::color(scripting::detail::checkColor(L, index));
                    return true;
                case K::Quat:
                    if (lua_touserdatatagged(L, index, scripting::detail::QuaternionUserdata) == nullptr) { err = "expected a Quaternion"; return false; }
                    out = NetValue::quat(scripting::detail::checkQuaternion(L, index));
                    return true;
                case K::Instance: {
                    Instance *instance = instances.at(L, index);
                    if (instance == nullptr) { err = "expected an Instance that still exists"; return false; }
                    const std::uint32_t id = net.replicator().idOf(instance);
                    if (id == 0) { err = "that Instance is not replicated, so the other side has no copy of it"; return false; }
                    out = NetValue::instance(id);
                    return true;
                }
                case K::Optional:
                    if (lua_isnil(L, index)) { out = NetValue{}; return true; }
                    return toValue(L, index, *t.inner, out, err, depth + 1);
                case K::Array: {
                    if (!lua_istable(L, index)) { err = "expected an array"; return false; }
                    const int n = lua_objlen(L, index);
                    if (n < 0 || static_cast<std::uint32_t>(n) > t.maxLen) { err = "array too long"; return false; }
                    out = NetValue{}; out.kind = NetValue::Kind::List;
                    for (int i = 1; i <= n; ++i) {
                        lua_rawgeti(L, index, i);
                        NetValue item;
                        const bool ok = toValue(L, -1, *t.inner, item, err, depth + 1);
                        lua_pop(L, 1);
                        if (!ok) return false;
                        out.list.push_back(std::move(item));
                    }
                    return true;
                }
                case K::Struct: {
                    if (!lua_istable(L, index)) { err = "expected a table"; return false; }
                    out = NetValue{}; out.kind = NetValue::Kind::Struct;
                    for (const auto &[name, ft] : t.fields) {
                        lua_getfield(L, index, name.c_str());
                        NetValue field;
                        const bool nilOk = lua_isnil(L, -1) && ft->kind == K::Optional;
                        const bool ok = nilOk || toValue(L, -1, *ft, field, err, depth + 1);
                        lua_pop(L, 1);
                        if (!ok) { err = name + ": " + err; return false; }
                        if (!nilOk) out.fields.emplace_back(name, std::move(field));
                    }
                    return true;
                }
            }
            return false;
        }

        void pushValue(lua_State *L, const NetValue &v, const NetType &t) {
            using K = NetType::Kind;
            switch (t.kind) {
                case K::Bool: lua_pushboolean(L, v.b); return;
                case K::Int: lua_pushnumber(L, static_cast<double>(v.i)); return;
                case K::Float: lua_pushnumber(L, v.f); return;
                case K::String: case K::Bytes: lua_pushlstring(L, v.s.data(), v.s.size()); return;
                case K::Vec3: lua_pushvector(L, v.v.x, v.v.y, v.v.z); return;
                case K::Color: scripting::detail::pushColor(L, v.v); return;
                case K::Quat: scripting::detail::pushRotation(L, v.q); return;
                case K::Instance: instances.push(L, net.replicator().find(v.id)); return;
                case K::Optional:
                    if (v.kind == NetValue::Kind::Nil) lua_pushnil(L); else pushValue(L, v, *t.inner);
                    return;
                case K::Array:
                    lua_createtable(L, static_cast<int>(v.list.size()), 0);
                    for (std::size_t i = 0; i < v.list.size(); ++i) { pushValue(L, v.list[i], *t.inner); lua_rawseti(L, -2, static_cast<int>(i + 1)); }
                    return;
                case K::Struct:
                    lua_createtable(L, 0, static_cast<int>(t.fields.size()));
                    for (const auto &[name, ft] : t.fields) {
                        if (const NetValue *f = v.field(name)) pushValue(L, *f, *ft); else lua_pushnil(L);
                        lua_setfield(L, -2, name.c_str());
                    }
                    return;
            }
        }

        // ---- players ----------------------------------------------------------------------
        void pushPlayer(lua_State *L, const PeerId peer) {
            if (const auto it = playerRefs.find(peer); it != playerRefs.end()) { lua_getref(L, it->second); return; }
            lua_createtable(L, 0, 4);
            const auto found = net.players().find(peer);
            const std::string name = found != net.players().end() ? found->second.name : "Player";
            lua_pushlstring(L, name.data(), name.size()); lua_setfield(L, -2, "Name");
            lua_pushnumber(L, peer); lua_setfield(L, -2, "UserId");
            lua_pushlightuserdata(L, this);
            lua_pushnumber(L, peer);
            lua_pushcclosure(L, [](lua_State *S) -> int {
                from(S).net.kick(static_cast<PeerId>(lua_tonumber(S, lua_upvalueindex(2))), luaL_optstring(S, 2, ""));
                return 0;
            }, "Kick", 2);
            lua_setfield(L, -2, "Kick");
            lua_pushlightuserdata(L, this);
            lua_pushnumber(L, peer);
            lua_pushcclosure(L, [](lua_State *S) -> int {
                lua_pushnumber(S, from(S).net.pingSeconds(static_cast<PeerId>(lua_tonumber(S, lua_upvalueindex(2)))) * 1000.0);
                return 1;
            }, "GetPing", 2);
            lua_setfield(L, -2, "GetPing");
            lua_setreadonly(L, -1, true);
            playerRefs[peer] = lua_ref(L, -1);
        }
        PeerId playerArg(lua_State *L, int index) {
            luaL_checktype(L, index, LUA_TTABLE);
            lua_getfield(L, index, "UserId");
            const auto id = static_cast<PeerId>(luaL_optnumber(L, -1, 0));
            lua_pop(L, 1);
            return id;
        }

        // ---- packets ----------------------------------------------------------------------
        static std::string packetName(lua_State *L) {
            lua_getfield(L, 1, "Name");
            size_t n = 0; const char *p = lua_tolstring(L, -1, &n);
            std::string name = p ? std::string{p, n} : std::string{};
            lua_pop(L, 1);
            return name;
        }
        [[nodiscard]] int idOrError(lua_State *L, const std::string &name) {
            const int id = net.packetId(name);
            if (id < 0 || !net.sealed()) luaL_error(L, "packet '%s' cannot be used yet: the network starts after the first script finishes loading", name.c_str());
            return id;
        }
        void convertOrError(lua_State *L, int argIndex, const NetType &t, NetValue &out) {
            std::string err;
            if (!toValue(L, argIndex, t, out, err)) luaL_error(L, "%s", err.c_str());
        }
        void failIf(lua_State *L, const NetworkService::Result &r) { if (!r.ok) luaL_error(L, "%s", r.error.c_str()); }

        static int fireServer(lua_State *L) {
            Impl &b = from(L); const std::string name = packetName(L); const int id = b.idOrError(L, name);
            NetValue v; b.convertOrError(L, 2, b.net.packet(id).args, v);
            b.failIf(L, b.net.fireServer(id, v));
            return 0;
        }
        static int fireClient(lua_State *L) {
            Impl &b = from(L); const std::string name = packetName(L); const int id = b.idOrError(L, name);
            const PeerId player = b.playerArg(L, 2);
            NetValue v; b.convertOrError(L, 3, b.net.packet(id).args, v);
            b.failIf(L, b.net.fireClient(player, id, v));
            return 0;
        }
        static int fireAllClients(lua_State *L) {
            Impl &b = from(L); const std::string name = packetName(L); const int id = b.idOrError(L, name);
            NetValue v; b.convertOrError(L, 2, b.net.packet(id).args, v);
            b.failIf(L, b.net.fireAllClients(id, v));
            return 0;
        }
        // Calls yield until the reply: (value) on success, (nil, message) on failure or timeout.
        int invokeCommon(lua_State *L, const bool toServer) {
            const std::string name = packetName(L); const int id = idOrError(L, name);
            PeerId player = 0; int argIndex = 2;
            if (!toServer) { player = playerArg(L, 2); argIndex = 3; }
            NetValue v; convertOrError(L, argIndex, net.packet(id).args, v);
            lua_pushthread(L); lua_State *self = lua_tothread(L, -1); lua_pop(L, 1);
            if (!tasks.park(self)) luaL_error(L, "calls that wait for a reply must run in a task thread: wrap them in task.spawn");
            const auto done = [this, self, id](bool ok, NetValue value, const std::string &error) {
                const NetType &returns = net.packet(id).returns;
                tasks.wake(self, [this, ok, value = std::move(value), error, &returns](lua_State *T) {
                    if (ok) { pushValue(T, value, returns); return 1; }
                    lua_pushnil(T); lua_pushlstring(T, error.data(), error.size());
                    return 2;
                });
            };
            const auto r = toServer ? net.invokeServer(id, v, done) : net.invokeClient(player, id, v, done);
            if (!r.ok) {
                tasks.wake(self, {});   // un-park before raising
                luaL_error(L, "%s", r.error.c_str());
            }
            return lua_yield(L, 0);
        }
        static int invokeServer(lua_State *L) { return from(L).invokeCommon(L, true); }
        static int invokeClient(lua_State *L) { return from(L).invokeCommon(L, false); }

        // packet.OnServerInvoke = function(player, args) return value end
        static int packetNewIndex(lua_State *L) {
            Impl &b = from(L); const std::string name = packetName(L);
            const std::string key = luaL_checkstring(L, 2);
            if (key != "OnServerInvoke" && key != "OnClientInvoke") luaL_error(L, "'%s' is not a settable member of a packet", key.c_str());
            const int id = b.net.packetId(name);
            if (id >= 0 && b.net.sealed()) {
                const auto &def = b.net.packet(id);
                const bool wantsServer = def.direction == NetworkService::Direction::ClientToServer;
                if (def.kind != NetworkService::Kind::Function || (key == "OnServerInvoke") != wantsServer)
                    luaL_error(L, "packet '%s' has no %s", name.c_str(), key.c_str());
            }
            if (const auto old = b.handlers.find(name); old != b.handlers.end()) { lua_unref(L, old->second); b.handlers.erase(old); }
            if (!lua_isnil(L, 3)) {
                luaL_checktype(L, 3, LUA_TFUNCTION);
                lua_pushvalue(L, 3);
                b.handlers[name] = lua_ref(L, -1);
                lua_pop(L, 1);
            }
            return 0;
        }

        static int makePacket(lua_State *L, const bool isFunction) {
            Impl &b = from(L);
            const std::string name = luaL_checkstring(L, 1);
            luaL_checktype(L, 2, LUA_TTABLE);
            NetworkService::PacketDef def;
            def.name = name;
            def.kind = isFunction ? NetworkService::Kind::Function : NetworkService::Kind::Event;
            lua_getfield(L, 2, "Direction");
            const std::string dir = luaL_optstring(L, -1, "ClientToServer");
            lua_pop(L, 1);
            if (dir == "ClientToServer") def.direction = NetworkService::Direction::ClientToServer;
            else if (dir == "ServerToClient") def.direction = NetworkService::Direction::ServerToClient;
            else luaL_error(L, "Direction must be \"ClientToServer\" or \"ServerToClient\"");
            lua_getfield(L, 2, "Reliable");
            def.reliable = lua_isnil(L, -1) ? true : lua_toboolean(L, -1) != 0;
            lua_pop(L, 1);
            lua_getfield(L, 2, "MaxPerSecond");
            def.maxPerSecond = static_cast<unsigned>(std::clamp(luaL_optnumber(L, -1, 60.0), 1.0, 10000.0));
            lua_pop(L, 1);
            lua_getfield(L, 2, "Args");
            def.args.kind = NetType::Kind::Struct;
            if (!lua_isnil(L, -1)) {
                luaL_checktype(L, -1, LUA_TTABLE);
                std::vector<std::pair<std::string, std::shared_ptr<const NetType>>> fields;
                lua_pushnil(L);
                while (lua_next(L, -2) != 0) {
                    if (lua_type(L, -2) != LUA_TSTRING) luaL_error(L, "Args keys must be field names");
                    fields.emplace_back(lua_tostring(L, -2), b.sharedTypeAt(L, -1));
                    lua_pop(L, 1);
                }
                std::ranges::sort(fields, {}, &decltype(fields)::value_type::first);
                def.args.fields = std::move(fields);
            }
            lua_pop(L, 1);
            if (isFunction) {
                lua_getfield(L, 2, "Returns");
                def.returns = *b.sharedTypeAt(L, -1);
                lua_pop(L, 1);
            }
            const auto r = b.net.definePacket(def);
            if (!r.ok) luaL_error(L, "%s", r.error.c_str());

            lua_createtable(L, 0, 8);
            lua_pushlstring(L, name.data(), name.size()); lua_setfield(L, -2, "Name");
            const auto method = [&](const char *key, lua_CFunction fn) {
                lua_pushlightuserdata(L, &b);
                lua_pushcclosure(L, fn, key, 1);
                lua_setfield(L, -2, key);
            };
            const bool toServer = def.direction == NetworkService::Direction::ClientToServer;
            if (!isFunction) {
                if (toServer) method("FireServer", fireServer);
                else { method("FireClient", fireClient); method("FireAllClients", fireAllClients); }
                auto signal = std::make_shared<Signal>(L);
                b.signals[name] = signal;
                pushSignal(L, signal);
                lua_setfield(L, -2, toServer ? "OnServerEvent" : "OnClientEvent");
            } else {
                method(toServer ? "InvokeServer" : "InvokeClient", toServer ? invokeServer : invokeClient);
            }
            lua_createtable(L, 0, 1);
            lua_pushlightuserdata(L, &b);
            lua_pushcclosure(L, packetNewIndex, "__newindex", 1);
            lua_setfield(L, -2, "__newindex");
            lua_setmetatable(L, -2);
            return 1;
        }
        static int makeEvent(lua_State *L) { return makePacket(L, false); }
        static int makeFunction(lua_State *L) { return makePacket(L, true); }

        // ---- receiving (called by the service) -------------------------------------------------
        void hook() {
            net.onEvent = [this](int id, PeerId from, NetValue &&args) {
                const auto &def = net.packet(id);
                const auto it = signals.find(def.name);
                if (it == signals.end()) return;
                const bool toServer = def.direction == NetworkService::Direction::ClientToServer;
                dispatchSignal(*it->second, invoke, [this, from, toServer, &def, &args](lua_State *L) {
                    int n = 0;
                    if (toServer) { pushPlayer(L, from); ++n; }
                    pushValue(L, args, def.args); return n + 1;
                }, diagnostics);
            };
            net.onInvoke = [this](int id, PeerId from, NetValue &&args, NetValue &result, std::string &error) {
                const auto &def = net.packet(id);
                const auto it = handlers.find(def.name);
                if (it == handlers.end()) return false;
                const bool toServer = def.direction == NetworkService::Direction::ClientToServer;
                bool ok = false;
                const std::function<void(lua_State *)> read = [&](lua_State *T) {
                    std::string why;
                    ok = toValue(T, -1, def.returns, result, why);
                    if (!ok) error = "handler returned a value that does not match the declared type: " + why;
                };
                const std::string failure = invokeReading(it->second, [this, from, toServer, &def, &args](lua_State *L) {
                    int n = 0;
                    if (toServer) { pushPlayer(L, from); ++n; }
                    pushValue(L, args, def.args); return n + 1;
                }, read);
                if (!failure.empty()) { error = failure; return false; }
                return ok;
            };
            addedLink = net.PlayerAdded.connect([this](PeerId id, std::string) {
                dispatchSignal(*playerAdded, invoke, [this, id](lua_State *L) { pushPlayer(L, id); return 1; }, diagnostics);
            });
            removingLink = net.PlayerRemoving.connect([this](PeerId id, std::string reason) {
                dispatchSignal(*playerRemoving, invoke, [this, id](lua_State *L) { pushPlayer(L, id); return 1; }, diagnostics);
                if (const auto it = playerRefs.find(id); it != playerRefs.end()) { lua_unref(state, it->second); playerRefs.erase(it); }
            });
            connectedLink = net.Connected.connect([this]() {
                dispatchSignal(*connected, invoke, [](lua_State *) { return 0; }, diagnostics);
            });
            connectFailedLink = net.ConnectFailed.connect([this](std::string reason) {
                dispatchSignal(*connectFailed, invoke, [reason](lua_State *L) {
                    lua_pushlstring(L, reason.data(), reason.size()); return 1;
                }, diagnostics);
            });
            disconnectedLink = net.Disconnected.connect([this](std::string reason, bool kicked) {
                dispatchSignal(*disconnected, invoke, [reason, kicked](lua_State *L) {
                    lua_pushlstring(L, reason.data(), reason.size()); lua_pushboolean(L, kicked); return 2;
                }, diagnostics);
            });
        }

        // ---- the Net table ---------------------------------------------------------------------
        template<class F> void member(lua_State *L, const char *key, F fn) {
            lua_pushlightuserdata(L, this);
            lua_pushcclosure(L, fn, key, 1);
            lua_setfield(L, -2, key);
        }

        void install() {
            lua_State *L = state;
            lua_createtable(L, 0, 32);
            member(L, "Event", makeEvent);
            member(L, "Function", makeFunction);
            member(L, "Bool", [](lua_State *S) { NetType t; t.kind = NetType::Kind::Bool; return from(S).newType(S, t); });
            member(L, "Int", [](lua_State *S) {
                NetType t; t.kind = NetType::Kind::Int;
                t.min = static_cast<std::int64_t>(luaL_checknumber(S, 1)); t.max = static_cast<std::int64_t>(luaL_checknumber(S, 2));
                if (t.min > t.max || t.max - t.min > (1ll << 53)) luaL_error(S, "Net.Int needs min <= max and a range below 2^53");
                return from(S).newType(S, t);
            });
            member(L, "UInt", [](lua_State *S) {
                NetType t; t.kind = NetType::Kind::Int; t.min = 0; t.max = static_cast<std::int64_t>(luaL_checknumber(S, 1));
                if (t.max < 0 || t.max > (1ll << 53)) luaL_error(S, "Net.UInt needs a maximum between 0 and 2^53");
                return from(S).newType(S, t);
            });
            member(L, "Float", [](lua_State *S) {
                NetType t; t.kind = NetType::Kind::Float;
                t.fmin = luaL_checknumber(S, 1); t.fmax = luaL_checknumber(S, 2); t.step = luaL_optnumber(S, 3, 0.01);
                if (!(t.fmin < t.fmax) || !(t.step > 0) || (t.fmax - t.fmin) / t.step > 4294967295.0) luaL_error(S, "Net.Float(min, max, step): need min < max, step > 0, and at most 2^32 steps");
                return from(S).newType(S, t);
            });
            member(L, "String", [](lua_State *S) {
                NetType t; t.kind = NetType::Kind::String; t.maxLen = static_cast<std::uint32_t>(std::clamp(luaL_checknumber(S, 1), 0.0, 65535.0));
                return from(S).newType(S, t);
            });
            member(L, "Bytes", [](lua_State *S) {
                NetType t; t.kind = NetType::Kind::Bytes; t.maxLen = static_cast<std::uint32_t>(std::clamp(luaL_checknumber(S, 1), 0.0, 65535.0));
                return from(S).newType(S, t);
            });
            member(L, "Vector3", [](lua_State *S) {
                NetType t; t.kind = NetType::Kind::Vec3; t.fmax = luaL_optnumber(S, 1, 4096.0); t.step = luaL_optnumber(S, 2, 0.01);
                if (!(t.fmax > 0) || !(t.step > 0) || 2 * t.fmax / t.step > 4294967295.0) luaL_error(S, "Net.Vector3(range, step): need range > 0, step > 0, and at most 2^32 steps");
                return from(S).newType(S, t);
            });
            member(L, "Quaternion", [](lua_State *S) { NetType t; t.kind = NetType::Kind::Quat; return from(S).newType(S, t); });
            member(L, "Color3", [](lua_State *S) { NetType t; t.kind = NetType::Kind::Color; return from(S).newType(S, t); });
            member(L, "Instance", [](lua_State *S) { NetType t; t.kind = NetType::Kind::Instance; t.className = luaL_optstring(S, 1, ""); return from(S).newType(S, t); });
            member(L, "Optional", [](lua_State *S) { NetType t; t.kind = NetType::Kind::Optional; t.inner = from(S).sharedTypeAt(S, 1); return from(S).newType(S, t); });
            member(L, "Array", [](lua_State *S) {
                NetType t; t.kind = NetType::Kind::Array; t.inner = from(S).sharedTypeAt(S, 1);
                t.maxLen = static_cast<std::uint32_t>(std::clamp(luaL_checknumber(S, 2), 0.0, 4096.0));
                if (const auto why = validateType(t); !why.empty()) luaL_error(S, "%s", why.c_str());
                return from(S).newType(S, t);
            });
            member(L, "Struct", [](lua_State *S) {
                luaL_checktype(S, 1, LUA_TTABLE);
                NetType t; t.kind = NetType::Kind::Struct;
                std::vector<std::pair<std::string, std::shared_ptr<const NetType>>> fields;
                lua_pushnil(S);
                while (lua_next(S, 1) != 0) {
                    if (lua_type(S, -2) != LUA_TSTRING) luaL_error(S, "Struct keys must be field names");
                    fields.emplace_back(lua_tostring(S, -2), from(S).sharedTypeAt(S, -1));
                    lua_pop(S, 1);
                }
                std::ranges::sort(fields, {}, &decltype(fields)::value_type::first);
                t.fields = std::move(fields);
                if (const auto why = validateType(t); !why.empty()) luaL_error(S, "%s", why.c_str());
                return from(S).newType(S, t);
            });
            member(L, "IsServer", [](lua_State *S) { lua_pushboolean(S, from(S).net.hasServer()); return 1; });
            member(L, "IsClient", [](lua_State *S) { lua_pushboolean(S, from(S).net.hasLocalClient()); return 1; });
            member(L, "GetRole", [](lua_State *S) {
                static const char *names[] = {"Standalone", "Server", "Host", "Client"};
                lua_pushstring(S, names[static_cast<int>(from(S).net.role())]);
                return 1;
            });
            // ---- changing role while the game runs ----
            // Net.ReplicateWorld(false): before the game starts, say the World is not replicated (packets only).
            member(L, "ReplicateWorld", [](lua_State *S) {
                const auto r = from(S).net.setReplicatesWorld(lua_toboolean(S, 1) != 0);
                if (!r.ok) luaL_error(S, "%s", r.error.c_str());
                return 0;
            });
            // Net.Host(port?, lobby?) -> ok, error. Net.Join("host[:port]") -> ok, error (then Connected or ConnectFailed).
            member(L, "Host", [](lua_State *S) {
                const auto port = static_cast<std::uint16_t>(std::clamp(luaL_optnumber(S, 1, 0.0), 0.0, 65535.0));
                const auto r = from(S).net.host(port, luaL_optstring(S, 2, ""));
                lua_pushboolean(S, r.ok);
                if (r.ok) return 1;
                lua_pushlstring(S, r.error.data(), r.error.size());
                return 2;
            });
            member(L, "Join", [](lua_State *S) {
                const auto r = from(S).net.join(luaL_checkstring(S, 1));
                lua_pushboolean(S, r.ok);
                if (r.ok) return 1;
                lua_pushlstring(S, r.error.data(), r.error.size());
                return 2;
            });
            member(L, "SetName", [](lua_State *S) { from(S).net.setPlayerName(luaL_checkstring(S, 1)); return 0; });
            member(L, "Leave", [](lua_State *S) { from(S).net.leave(); return 0; });
            // Net.FindHosts() asks the LAN; Net.GetHosts() is what has answered so far.
            member(L, "FindHosts", [](lua_State *S) { lua_pushboolean(S, from(S).net.findHosts()); return 1; });
            member(L, "GetHosts", [](lua_State *S) {
                lua_createtable(S, 0, 0);
                int i = 1;
                for (const auto &host : from(S).net.hosts()) {
                    lua_createtable(S, 0, 6);
                    const std::string address = host.endpoint.toString();
                    lua_pushlstring(S, host.name.data(), host.name.size()); lua_setfield(S, -2, "Name");
                    lua_pushlstring(S, host.info.data(), host.info.size()); lua_setfield(S, -2, "Lobby");
                    lua_pushlstring(S, address.data(), address.size()); lua_setfield(S, -2, "Address");
                    lua_pushnumber(S, host.players); lua_setfield(S, -2, "Players");
                    lua_pushnumber(S, host.maxPlayers); lua_setfield(S, -2, "MaxPlayers");
                    lua_rawseti(S, -2, i++);
                }
                return 1;
            });
            // True on a client whose link to the server is up.
            member(L, "IsLinked", [](lua_State *S) { lua_pushboolean(S, from(S).net.linked()); return 1; });
            member(L, "GetPlayers", [](lua_State *S) {
                Impl &b = from(S);
                lua_createtable(S, 0, 0);
                int i = 1;
                for (const auto &[id, player] : b.net.players()) { b.pushPlayer(S, id); lua_rawseti(S, -2, i++); }
                return 1;
            });
            member(L, "GetLocalPlayer", [](lua_State *S) {
                Impl &b = from(S);
                if (b.net.localPlayer() == 0) lua_pushnil(S); else b.pushPlayer(S, b.net.localPlayer());
                return 1;
            });
            member(L, "Kick", [](lua_State *S) {
                Impl &b = from(S);
                if (!b.net.hasServer()) luaL_error(S, "only the server can kick players");
                b.net.kick(b.playerArg(S, 2), luaL_optstring(S, 3, ""));
                return 0;
            });
            member(L, "SetViewpoint", [](lua_State *S) {
                Impl &b = from(S);
                const float *v = luaL_checkvector(S, 3);
                b.net.setViewpoint(b.playerArg(S, 2), {v[0], v[1], v[2]});
                return 0;
            });
            member(L, "SetNetworkOwner", [](lua_State *S) {
                Impl &b = from(S);
                if (!b.net.hasServer()) luaL_error(S, "only the server assigns network owners");
                Instance *instance = b.instances.at(S, 2);
                if (instance == nullptr) luaL_error(S, "expected an Instance");
                const PeerId owner = lua_isnoneornil(S, 3) ? PeerId{0} : b.playerArg(S, 3);
                if (!b.net.setNetworkOwner(*instance, owner))
                    luaL_error(S, "cannot hand this to that player (it must be a replicated part and the player must be connected)");
                return 0;
            });
            member(L, "GetNetworkOwner", [](lua_State *S) {
                Impl &b = from(S);
                Instance *instance = b.instances.at(S, 2);
                if (instance == nullptr) luaL_error(S, "expected an Instance");
                const PeerId owner = b.net.networkOwner(*instance);
                if (owner == 0) lua_pushnil(S); else b.pushPlayer(S, owner);
                return 1;
            });
            member(L, "IsNetworkOwner", [](lua_State *S) {
                Impl &b = from(S);
                Instance *instance = b.instances.at(S, 2);
                if (instance == nullptr) luaL_error(S, "expected an Instance");
                lua_pushboolean(S, b.net.ownsInstance(*instance));
                return 1;
            });
            member(L, "SetReplication", [](lua_State *S) {
                Impl &b = from(S);
                Instance *instance = b.instances.at(S, 2);
                if (instance == nullptr) luaL_error(S, "expected an Instance");
                const std::string mode = luaL_checkstring(S, 3);
                if (!b.net.hasServer()) luaL_error(S, "only the server decides what replicates");
                if (mode == "Auto") b.net.replicator().setReplication(*instance, Replication::Auto);
                else if (mode == "Always") b.net.replicator().setReplication(*instance, Replication::Always);
                else if (mode == "Never") b.net.replicator().setReplication(*instance, Replication::Never);
                else luaL_error(S, "mode must be \"Auto\", \"Always\" or \"Never\"");
                return 0;
            });
            pushSignal(L, playerAdded); lua_setfield(L, -2, "PlayerAdded");
            pushSignal(L, playerRemoving); lua_setfield(L, -2, "PlayerRemoving");
            pushSignal(L, disconnected); lua_setfield(L, -2, "Disconnected");
            pushSignal(L, connected); lua_setfield(L, -2, "Connected");
            pushSignal(L, connectFailed); lua_setfield(L, -2, "ConnectFailed");
            lua_setreadonly(L, -1, true);
            lua_pushvalue(L, -1);
            lua_setglobal(L, "__york_net");
            // game.Net and game.NetworkService
            lua_getglobal(L, "game");
            if (lua_istable(L, -1)) {
                lua_getglobal(L, "__york_net"); lua_setfield(L, -2, "Net");
                lua_getglobal(L, "__york_net"); lua_setfield(L, -2, "NetworkService");
            }
            lua_pop(L, 2);
            lua_pushnil(L); lua_setglobal(L, "__york_net");
            hook();
        }
    };

    NetworkBridge::NetworkBridge(lua_State *state, NetworkService &service, Invoke invoke, InvokeReading reading,
                                 scripting::detail::TaskScheduler &tasks, InstanceAccess instances)
        : impl_{std::make_unique<Impl>(state, service, std::move(invoke), std::move(reading), tasks, std::move(instances))} {}
    NetworkBridge::~NetworkBridge() {
        impl_->net.onEvent = nullptr;
        impl_->net.onInvoke = nullptr;
        impl_->addedLink.disconnect();
        impl_->removingLink.disconnect();
        impl_->disconnectedLink.disconnect();
        impl_->connectedLink.disconnect();
        impl_->connectFailedLink.disconnect();
    }
    void NetworkBridge::install() { impl_->install(); }
    std::vector<std::string> NetworkBridge::takeDiagnostics() { return std::exchange(impl_->diagnostics, {}); }
}
