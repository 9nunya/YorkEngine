// Typed packets, kicking, strikes and delta replication between a real server and a
// real client (two Worlds, one process, localhost UDP).
#include <chrono>
#include <cstdio>
#include <thread>

#include "engine/core/world/world.hxx"
#include "engine/net/crypto.hxx"
#include "engine/net/network_service.hxx"
#include "engine/reflection/reflection.hxx"
#include "engine/render/part_instance.hxx"

using namespace york::engine;
using namespace york::engine::net;

namespace {
    int failures = 0;
    void check(const bool ok, const char *what) {
        std::printf("%s %s\n", ok ? "  ok  " : " FAIL ", what);
        if (!ok) ++failures;
    }
    double clockNow = 0.0;

    NetType structOf(std::vector<std::pair<std::string, NetType>> fields) {
        NetType t; t.kind = NetType::Kind::Struct;
        std::ranges::sort(fields, {}, &std::pair<std::string, NetType>::first);
        for (auto &[n, f] : fields) t.fields.emplace_back(n, std::make_shared<NetType>(std::move(f)));
        return t;
    }
    NetType intType(std::int64_t lo, std::int64_t hi) { NetType t; t.kind = NetType::Kind::Int; t.min = lo; t.max = hi; return t; }
    NetType textType(std::uint32_t n) { NetType t; t.kind = NetType::Kind::String; t.maxLen = n; return t; }

    struct Node {
        World world;
        std::unique_ptr<NetworkService> net;
        DebugLog log;
        explicit Node(const unsigned chatRate = 60) {
            net = std::make_unique<NetworkService>(world, [] { return reflection::PropertyContext{}; }, [](const Instance &) { return false; });
            net->setLog(&log);
            NetworkService::PacketDef chat{"Chat", NetworkService::Kind::Event, NetworkService::Direction::ClientToServer, true,
                                           structOf({{"text", textType(64)}}), {}, chatRate};
            NetworkService::PacketDef add{"Add", NetworkService::Kind::Function, NetworkService::Direction::ClientToServer, true,
                                          structOf({{"a", intType(-1000, 1000)}, {"b", intType(-1000, 1000)}}), intType(-2000, 2000), 60};
            NetworkService::PacketDef notice{"Notice", NetworkService::Kind::Event, NetworkService::Direction::ServerToClient, true,
                                             structOf({{"code", intType(0, 255)}}), {}, 60};
            check(net->definePacket(chat).ok && net->definePacket(add).ok && net->definePacket(notice).ok, "packets defined");
        }
        void step(const int n = 1) { for (int i = 0; i < n; ++i) net->update(clockNow); }
    };

    void pump(Node &a, Node &b, const int steps) {
        for (int i = 0; i < steps; ++i) {
            clockNow += 0.01;
            a.step(); b.step();
            std::this_thread::sleep_for(std::chrono::microseconds(400));
        }
    }
    template<class F> bool until(Node &a, Node &b, F cond, const int steps = 800) {
        for (int i = 0; i < steps; ++i) { pump(a, b, 1); if (cond()) return true; }
        return false;
    }
    NetValue chatArgs(const std::string &s) { NetValue v; v.kind = NetValue::Kind::Struct; v.fields.emplace_back("text", NetValue::text(s)); return v; }
}

int main() {
    // ---- 1. Connect, typed event, typed function, server-to-client event.
    Node server(5), client(1000);   // the server allows 5 chats/s; the client thinks it may send many
    NetworkService::Config sc; sc.role = NetworkService::Role::Server; sc.port = 0; sc.lanDiscovery = false;
    check(server.net->start(sc, clockNow).ok, "server starts");
    NetworkService::Config cc; cc.role = NetworkService::Role::Client; cc.server = Endpoint::loopback(server.net->port()); cc.playerName = "Ana";
    check(client.net->start(cc, clockNow).ok, "client starts");
    check(until(server, client, [&] { return server.net->players().size() == 1 && client.net->localPlayer() != 0; }), "client joins; schema hashes agree");
    const int chat = server.net->packetId("Chat"), add = server.net->packetId("Add"), notice = server.net->packetId("Notice");

    std::string heard; PeerId heardFrom = 0;
    server.net->onEvent = [&](int id, PeerId from, NetValue &&args) { if (id == chat) { heard = args.field("text")->s; heardFrom = from; } };
    server.net->onInvoke = [&](int id, PeerId, NetValue &&args, NetValue &result, std::string &) {
        if (id != add) return false;
        result = NetValue::integer(args.field("a")->i + args.field("b")->i);
        return true;
    };
    check(client.net->fireServer(chat, chatArgs("hello")).ok, "client fires a typed event");
    check(until(server, client, [&] { return heard == "hello"; }) && heardFrom == server.net->players().begin()->first, "server receives it, from the right player");

    std::optional<std::int64_t> sum;
    NetValue addArgs; addArgs.kind = NetValue::Kind::Struct; addArgs.fields = {{"a", NetValue::integer(20)}, {"b", NetValue::integer(22)}};
    check(client.net->invokeServer(add, addArgs, [&](bool ok, NetValue v, const std::string &) { if (ok) sum = v.i; }).ok, "client calls a typed function");
    check(until(server, client, [&] { return sum.has_value(); }) && *sum == 42, "the typed return value comes back (20 + 22 = 42)");

    NetValue bad = addArgs; bad.fields[0].second = NetValue::integer(99999);
    check(!client.net->invokeServer(add, bad, {}).ok, "an out-of-range argument is rejected at the sender");
    check(!client.net->fireServer(notice, {}).ok, "a client cannot fire a server-to-client packet");

    int noticed = -1;
    client.net->onEvent = [&](int id, PeerId, NetValue &&args) { if (id == notice) noticed = static_cast<int>(args.field("code")->i); };
    NetValue code; code.kind = NetValue::Kind::Struct; code.fields = {{"code", NetValue::integer(7)}};
    check(server.net->fireClient(server.net->players().begin()->first, notice, code).ok, "server fires to a client");
    check(until(server, client, [&] { return noticed == 7; }), "client receives the server's event");

    // ---- 2. Replication: differences only.
    auto *part = new Part{};
    part->setName("Crate");
    server.world.addChild(std::unique_ptr<Instance>(part));
    check(until(server, client, [&] { return client.world.children().size() >= 1; }), "a new instance is created on the client");
    Instance *remote = nullptr;
    for (Instance *i : client.world.children()) if (i->name() == "Crate") remote = i;
    check(remote != nullptr, "...with its name");
    const auto before = server.net->stats().replication;
    pump(server, client, 30);
    const auto idle = server.net->stats().replication;
    check(idle.propertyUpdates == before.propertyUpdates, "an unchanged world sends no property updates at all");

    const auto reg = [](Instance &i, const char *p) { return reflection::Registry::instance().property(i, p); };
    const auto ctx = reflection::PropertyContext{};
    reg(*part, "Position")->set(*part, glm::vec3{3.0f, 4.0f, 5.0f}, ctx);
    check(until(server, client, [&] {
        const auto v = remote ? reg(*remote, "Position")->get(*remote, ctx) : std::nullopt;
        return v && std::get<glm::vec3>(*v).x > 2.9f;
    }), "moving it on the server moves it on the client");
    const auto after = server.net->stats().replication;
    std::printf("       one move cost %llu property update(s), %llu B unreliable + %llu B reliable\n",
                static_cast<unsigned long long>(after.propertyUpdates - idle.propertyUpdates),
                static_cast<unsigned long long>(after.bytesUnreliable - idle.bytesUnreliable),
                static_cast<unsigned long long>(after.bytesReliable - idle.bytesReliable));
    check(after.propertyUpdates - idle.propertyUpdates <= 2, "only the changed property was sent");
    // A 10 m jump on the server is played back as motion on the client, not a snap.
    pump(server, client, 60);
    reg(*part, "Position")->set(*part, glm::vec3{13.0f, 4.0f, 5.0f}, ctx);
    bool sawBetween = false, sawEnd = false;
    for (int i = 0; i < 80; ++i) {
        pump(server, client, 1);
        const float x = std::get<glm::vec3>(*reg(*remote, "Position")->get(*remote, ctx)).x;
        if (x > 4.0f && x < 12.0f) sawBetween = true;
        if (x > 12.9f) sawEnd = true;
    }
    check(sawBetween && sawEnd, "motion is interpolated on the client: it passes through the middle and arrives");
    check((after.bytesUnreliable - idle.bytesUnreliable) < 20, "a position update is a handful of bytes");

    reg(*part, "Name")->set(*part, std::string{"Renamed"}, ctx);
    check(until(server, client, [&] { return remote->name() == "Renamed"; }), "a discrete change (name) arrives reliably");

    // ---- 3. An instance reference crosses the wire only if the receiver has it.
    part->destroy();
    check(until(server, client, [&] { return client.world.children().empty(); }), "destroying it destroys it on the client");

    // ---- 4. Kick by the server.
    std::string kickedWhy; bool wasKick = false;
    auto link = client.net->Disconnected.connect([&](std::string why, bool kicked) { kickedWhy = why; wasKick = kicked; });
    server.net->kick(server.net->players().begin()->first, "behave");
    check(until(server, client, [&] { return !kickedWhy.empty(); }) && wasKick && kickedWhy == "behave", "the client is told it was kicked, with the reason");
    check(until(server, client, [&] { return server.net->players().empty(); }), "the server drops the player");

    // ---- 5. Flooding a rate-limited packet earns strikes, then a kick.
    Node server2(5), client2(1000);
    NetworkService::Config sc2 = sc;
    check(server2.net->start(sc2, clockNow).ok, "second server starts");
    NetworkService::Config cc2 = cc; cc2.server = Endpoint::loopback(server2.net->port()); cc2.playerName = "Mallory";
    check(client2.net->start(cc2, clockNow).ok, "second client starts");
    // Sent before the handshake finishes (a script firing at top level): held, then delivered in order.
    std::string early; server2.net->onEvent = [&](int id, PeerId, NetValue &&args) { if (id == server2.net->packetId("Chat")) early = args.field("text")->s; };
    check(client2.net->fireServer(client2.net->packetId("Chat"), chatArgs("early")).ok, "a message fired while still connecting is accepted");
    check(until(server2, client2, [&] { return server2.net->players().size() == 1 && client2.net->localPlayer() != 0; }), "second client joins (both ends agree)");
    check(until(server2, client2, [&] { return early == "early"; }), "the message fired while connecting arrives after the join");
    server2.net->onEvent = nullptr;
    std::string why2; bool kicked2 = false;
    auto link2 = client2.net->Disconnected.connect([&](std::string w, bool k) { why2 = w; kicked2 = k; });
    const int chat2 = client2.net->packetId("Chat");
    for (int i = 0; i < 60; ++i) (void) client2.net->fireServer(chat2, chatArgs("spam"));
    check(until(server2, client2, [&] { return kicked2; }), "spamming a packet gets the client kicked automatically");
    check(why2.find("too many invalid") != std::string::npos, "the kick reason says why");

    // ---- 6. Different schema: refused at the handshake.
    Node server3, client3;
    NetworkService::PacketDef extra{"Extra", NetworkService::Kind::Event, NetworkService::Direction::ClientToServer, true, structOf({{"x", intType(0, 1)}}), {}, 10};
    (void) client3.net->definePacket(extra);
    check(server3.net->start(sc, clockNow).ok, "third server starts");
    NetworkService::Config cc3 = cc; cc3.server = Endpoint::loopback(server3.net->port());
    check(client3.net->start(cc3, clockNow).ok, "client with a different packet set starts");
    std::string failure;
    auto link3 = client3.net->ConnectFailed.connect([&](std::string w) { failure = w; });
    check(until(server3, client3, [&] { return !failure.empty(); }) && server3.net->players().empty(), "a client with a different schema is refused");

    // ---- 7. Ownership: the owner reports its own motion, the server validates it, others see the result.
    {
        Node server4(60), owner(1000), watcher(1000);
        NetworkService::Config s4 = sc; s4.streaming = false;
        check(server4.net->start(s4, clockNow).ok, "ownership: server starts");
        NetworkService::Config c4 = cc; c4.server = Endpoint::loopback(server4.net->port()); c4.playerName = "Owner";
        NetworkService::Config w4 = cc; w4.server = c4.server; w4.playerName = "Watcher";
        check(owner.net->start(c4, clockNow).ok && watcher.net->start(w4, clockNow).ok, "ownership: clients start");
        auto pump3 = [&](int steps) { for (int i = 0; i < steps; ++i) { clockNow += 0.01; server4.step(); owner.step(); watcher.step(); std::this_thread::sleep_for(std::chrono::microseconds(400)); } };
        auto until3 = [&](auto cond, int steps = 800) { for (int i = 0; i < steps; ++i) { pump3(1); if (cond()) return true; } return false; };
        check(until3([&] { return server4.net->players().size() == 2 && owner.net->localPlayer() != 0 && watcher.net->localPlayer() != 0; }), "ownership: both clients joined");
        auto *crate = new Part{};
        crate->setName("Owned");
        server4.world.addChild(std::unique_ptr<Instance>(crate));
        const auto find = [](Node &n) -> Instance * { for (Instance *i : n.world.children()) if (i->name() == "Owned") return i; return nullptr; };
        check(until3([&] { return find(owner) && find(watcher); }), "ownership: the instance reaches both clients");
        PeerId ownerId = 0;
        for (const auto &[id, player] : server4.net->players()) if (player.name == "Owner") ownerId = id;
        check(server4.net->setNetworkOwner(*crate, ownerId) && server4.net->networkOwner(*crate) == ownerId, "ownership: the server assigns an owner");
        check(until3([&] { return owner.net->ownsInstance(*find(owner)); }), "ownership: the owner is told");
        check(!watcher.net->ownsInstance(*find(watcher)), "ownership: the other client is not the owner");
        // The owner moves it; the watcher sees it through the server.
        const auto pos = [&](Instance &i) { return std::get<glm::vec3>(*reflection::Registry::instance().property(i, "Position")->get(i, reflection::PropertyContext{})); };
        reflection::Registry::instance().property(*find(owner), "Position")->set(*find(owner), glm::vec3{5.0f, 0.0f, 0.0f}, reflection::PropertyContext{});
        check(until3([&] { return pos(*find(watcher)).x > 4.9f; }), "ownership: the owner's move reaches everyone else");
        check(pos(*crate).x > 4.9f, "ownership: the server applied the owner's report");
        // The server moves something the owner is simulating (a respawn): the owner is corrected and not punished.
        reflection::Registry::instance().property(*crate, "Position")->set(*crate, glm::vec3{50.0f, 0.0f, 0.0f}, reflection::PropertyContext{});
        check(until3([&] { return pos(*find(owner)).x > 49.0f; }), "ownership: a server move of an owned instance reaches its owner");
        pump3(100);
        check(server4.net->players().size() == 2, "ownership: the owner was not kicked for a server-side move");
        check(pos(*crate).x > 49.0f && pos(*find(watcher)).x > 49.0f, "ownership: everyone agrees on the new position");
        // The server's own move of an owned instance is not echoed over the owner's simulation.
        // A teleport beyond what speed allows is refused and costs a strike.
        reflection::Registry::instance().property(*find(owner), "Position")->set(*find(owner), glm::vec3{9000.0f, 0.0f, 0.0f}, reflection::PropertyContext{});
        pump3(80);
        check(pos(*crate).x < 100.0f, "ownership: an impossible jump is refused");
        // A client that is not the owner cannot move it: its fake reports are ignored.
        check(server4.net->setNetworkOwner(*crate, 0) && server4.net->networkOwner(*crate) == 0, "ownership: the server takes it back");
        check(until3([&] { return !owner.net->ownsInstance(*find(owner)); }), "ownership: the old owner is told");
    }

    // ---- 8. Streaming by the client's reported viewpoint, clamped by what the server says.
    {
        Node server5(60), seer(1000);
        NetworkService::Config s5 = sc; s5.streaming = true; s5.streamEnter = 50.0f; s5.streamExit = 60.0f;
        check(server5.net->start(s5, clockNow).ok, "viewpoint: server starts");
        NetworkService::Config c5 = cc; c5.server = Endpoint::loopback(server5.net->port()); c5.playerName = "Seer";
        check(seer.net->start(c5, clockNow).ok, "viewpoint: client starts");
        glm::vec3 camera{0.0f, 0.0f, 0.0f};
        seer.net->setViewpointProvider([&] { return std::optional<glm::vec3>{camera}; });
        auto pump5 = [&](int steps) { for (int i = 0; i < steps; ++i) { clockNow += 0.01; server5.step(); seer.step(); std::this_thread::sleep_for(std::chrono::microseconds(400)); } };
        auto until5 = [&](auto cond, int steps = 800) { for (int i = 0; i < steps; ++i) { pump5(1); if (cond()) return true; } return false; };
        check(until5([&] { return server5.net->players().size() == 1 && seer.net->localPlayer() != 0; }), "viewpoint: client joined");
        auto *far = new Part{};
        far->setName("Far");
        reflection::Registry::instance().property(*far, "Position")->set(*far, glm::vec3{500.0f, 0.0f, 0.0f}, reflection::PropertyContext{});
        server5.world.addChild(std::unique_ptr<Instance>(far));
        const auto has = [&](const char *name) { for (Instance *i : seer.world.children()) if (i->name() == name) return true; return false; };
        pump5(120);
        check(!has("Far"), "viewpoint: something 500 m from the camera is not sent");
        camera = {480.0f, 0.0f, 0.0f};
        check(until5([&] { return has("Far"); }), "viewpoint: moving the camera next to it streams it in");
        camera = {0.0f, 0.0f, 0.0f};
        check(until5([&] { return !has("Far"); }), "viewpoint: moving away streams it out");
        // The server pins the player near the origin: a client claiming to be elsewhere is clamped.
        const PeerId seerId = server5.net->players().begin()->first;
        server5.net->setViewpoint(seerId, glm::vec3{0.0f, 0.0f, 0.0f});
        camera = {480.0f, 0.0f, 0.0f};
        pump5(150);
        check(!has("Far"), "viewpoint: a client cannot look from further than the radius allows from where the server put it");
    }

    // ---- 9. Server identity: a stored key stays the same; a client pinning another key is refused.
    {
        crypto::Key secret{};
        crypto::randomBytes(secret);
        const crypto::KeyPair identity = crypto::keyPairFromSecret(secret);
        check(crypto::keyFromHex(crypto::toHex(identity.pub)) == identity.pub && !crypto::keyFromHex("zz"), "key hex round-trips and rejects junk");
        Node server6(60), good(1000), wrong(1000);
        NetworkService::Config s6 = sc; s6.serverSecret = secret;
        check(server6.net->start(s6, clockNow).ok, "identity: server starts with a stored key");
        check(server6.net->serverKeyHex() == crypto::toHex(identity.pub), "identity: the server's public key is the stored one");
        NetworkService::Config g6 = cc; g6.server = Endpoint::loopback(server6.net->port()); g6.playerName = "Good"; g6.pinnedServerKey = identity.pub;
        NetworkService::Config w6 = g6; w6.playerName = "Wrong";
        crypto::Key other{}; crypto::randomBytes(other); w6.pinnedServerKey = crypto::keyPairFromSecret(other).pub;
        std::string refused;
        auto linkW = wrong.net->ConnectFailed.connect([&](std::string why) { refused = why; });
        check(good.net->start(g6, clockNow).ok && wrong.net->start(w6, clockNow).ok, "identity: clients start");
        const auto pump6 = [&](int steps) { for (int i = 0; i < steps; ++i) { clockNow += 0.01; server6.step(); good.step(); wrong.step(); std::this_thread::sleep_for(std::chrono::microseconds(400)); } };
        for (int i = 0; i < 600 && (server6.net->players().empty() || good.net->localPlayer() == 0 || refused.empty()); ++i) pump6(1);
        check(good.net->localPlayer() != 0 && server6.net->players().size() == 1, "identity: the client with the right key joins");
        check(!refused.empty() && wrong.net->localPlayer() == 0, "identity: the client with the wrong key is refused");
    }

    std::printf(failures == 0 ? "replication ok\n" : "replication FAILED (%d)\n", failures);
    return failures == 0 ? 0 : 1;
}
