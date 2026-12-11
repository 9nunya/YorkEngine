// Transport and handshake tests over real localhost UDP: encryption, compression,
// loss, and hostile traffic (garbage, forged handshakes, duplicated and corrupted
// datagrams, decompression bombs).
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <random>
#include <thread>

#include "engine/net/connection.hxx"
#include "engine/net/session.hxx"

using namespace york::engine::net;

namespace {
    int failures = 0;
    void check(const bool ok, const char *what) {
        std::printf("%s %s\n", ok ? "  ok  " : " FAIL ", what);
        if (!ok) ++failures;
    }

    double clockNow = 0.0;
    void pump(Session &a, Session *b, const int steps) {
        for (int i = 0; i < steps; ++i) {
            clockNow += 0.004;
            a.update(clockNow);
            if (b) b->update(clockNow);
            std::this_thread::sleep_for(std::chrono::microseconds(300));
        }
    }

    std::vector<std::uint8_t> bytesOf(const std::size_t n, const unsigned seed, const bool compressible) {
        std::mt19937 rng{seed};
        std::vector<std::uint8_t> v(n);
        for (std::size_t i = 0; i < n; ++i)
            v[i] = compressible ? static_cast<std::uint8_t>((i / 37) & 7) : static_cast<std::uint8_t>(rng());
        return v;
    }

    struct Pair {
        Session server;
        Session client;
        PeerId clientPeer{0};
        Pair(Session::Config s, Session::Config c) : server{std::move(s)}, client{std::move(c)} {}
        bool connect(const std::uint16_t viaPort, const std::string &name = "tester") {
            if (!server.isListening() && !server.listen(0)) return false;
            return client.connect(Endpoint::loopback(viaPort ? viaPort : server.port()), name, clockNow);
        }
    };

    std::optional<SessionEvent> waitEvent(Session &s, Session *other, const SessionEvent::Type type, const int steps = 600) {
        for (int i = 0; i < steps; ++i) {
            pump(s, other, 1);
            while (auto event = s.poll())
                if (event->type == type) return event;
        }
        return std::nullopt;
    }
}

int main() {
    // ---- 1. Handshake, encrypted echo, compression, fragmentation.
    {
        Session server{{}}, client{{}};
        check(server.listen(0), "server listens");
        check(client.connect(Endpoint::loopback(server.port()), "alice", clockNow), "client starts connecting");
        bool serverSaw = false, clientSaw = false;
        PeerId clientPeer = 0;
        for (int i = 0; i < 400 && !(serverSaw && clientSaw); ++i) {
            pump(server, &client, 1);
            while (auto e = server.poll()) if (e->type == SessionEvent::Type::Connected) { serverSaw = true; clientPeer = e->peer; check(e->playerName == "alice", "server learns the player name"); }
            while (auto e = client.poll()) if (e->type == SessionEvent::Type::Connected) clientSaw = true;
        }
        check(serverSaw && clientSaw, "handshake completes");

        const auto small = bytesOf(20, 1, false);
        const auto text = bytesOf(200000, 2, true);
        const auto noise = bytesOf(50000, 3, false);
        client.send(kServerPeer, small, false);
        client.send(kServerPeer, text, true);
        client.send(kServerPeer, noise, true);
        client.send(kServerPeer, small, true);
        std::vector<std::vector<std::uint8_t>> got;
        for (int i = 0; i < 1500 && got.size() < 4; ++i) {
            pump(server, &client, 1);
            while (auto e = server.poll()) if (e->type == SessionEvent::Type::Message) got.push_back(e->data);
            while (client.poll()) {}
        }
        check(got.size() == 4, "all four messages arrive");
        if (got.size() == 4) {
            check(got[0] == small, "unreliable payload intact");
            check(got[1] == text, "200 KB compressible message intact (fragmented + LZ4)");
            check(got[2] == noise, "50 KB incompressible message intact");
            check(got[3] == small, "reliable small intact, in order");
        }
        std::printf("       wire bytes for %zu payload bytes: %llu\n", text.size() + noise.size() + 2 * small.size(),
                    static_cast<unsigned long long>(client.bytesSent(kServerPeer)));
        check(client.bytesSent(kServerPeer) < text.size() / 2 + noise.size() + 20000, "compressible data is substantially smaller on the wire");

        // Per-datagram overhead of a tiny state update.
        const auto before = client.bytesSent(kServerPeer);
        client.send(kServerPeer, small, false);
        pump(client, &server, 3);
        std::printf("       a 20-byte unreliable update costs %llu body bytes (+19 header/tag)\n",
                    static_cast<unsigned long long>(client.bytesSent(kServerPeer) - before));
        (void) clientPeer;
    }

    // ---- 2. Heavy loss, both directions: reliable stays exactly-once and ordered.
    {
        Session server{{}}, client{{}};
        server.listen(0);
        client.connect(Endpoint::loopback(server.port()), "lossy", clockNow);
        check(waitEvent(client, &server, SessionEvent::Type::Connected).has_value(), "connects");
        server.setSimulatedLoss(0.3f);
        client.setSimulatedLoss(0.3f);
        for (std::uint32_t i = 0; i < 300; ++i) {
            ByteWriter w; w.u32(i); w.u32(i * 7);
            client.send(kServerPeer, w.bytes(), true);
        }
        std::uint32_t next = 0;
        bool ordered = true;
        for (int i = 0; i < 6000 && next < 300; ++i) {
            pump(client, &server, 1);
            while (auto e = server.poll()) if (e->type == SessionEvent::Type::Message) {
                ByteReader r{e->data};
                if (r.u32() != next) ordered = false;
                ++next;
            }
        }
        check(next == 300 && ordered, "300 reliable messages, 30% loss each way: all arrive once, in order");
    }

    // ---- 3. Version mismatch and a wrong pinned key.
    {
        Session::Config theirs; theirs.protocol = 2;
        Session server{{}}, client{theirs};
        server.listen(0);
        client.connect(Endpoint::loopback(server.port()), "old", clockNow);
        const auto failed = waitEvent(client, &server, SessionEvent::Type::ConnectFailed);
        check(failed && failed->reason == "version mismatch", "protocol mismatch is rejected with a reason");

        Session::Config pinWrong;
        pinWrong.pinnedServerKey = crypto::generateKeyPair().pub;
        Session server2{{}}, client2{pinWrong};
        server2.listen(0);
        client2.connect(Endpoint::loopback(server2.port()), "x", clockNow);
        check(waitEvent(client2, &server2, SessionEvent::Type::ConnectFailed).has_value() && server2.peerCount() == 0,
              "a client with the wrong pinned server key refuses to connect");

        Session server3{{}};
        server3.listen(0);
        Session::Config pinRight;
        pinRight.pinnedServerKey = server3.serverPublicKey();
        Session client3{pinRight};
        client3.connect(Endpoint::loopback(server3.port()), "x", clockNow);
        check(waitEvent(client3, &server3, SessionEvent::Type::Connected).has_value(), "the right pinned key connects");
    }

    // ---- 4. Hostile traffic at a server: nothing creates state or gets a reply it could reflect.
    {
        Session server{{}};
        server.listen(0);
        UdpSocket attacker;
        attacker.open(0);
        const Endpoint target = Endpoint::loopback(server.port());
        std::mt19937 rng{99};
        for (int i = 0; i < 300; ++i) {
            std::vector<std::uint8_t> junk(1 + rng() % 400);
            for (auto &b : junk) b = static_cast<std::uint8_t>(rng());
            if (i % 3 == 0) junk[0] = static_cast<std::uint8_t>(1 + rng() % 9);   // valid kinds, garbage bodies
            attacker.send(target, junk);
        }
        // A short Hello (would be a reflection lever) must get no answer.
        ByteWriter hello; hello.u8(1); hello.u32(0x314E4B59); hello.u32(1); hello.raw(crypto::generateKeyPair().pub);
        attacker.send(target, hello.bytes());
        // A Connect with a made-up cookie must at most draw a (smaller) challenge, never a peer.
        ByteWriter connect; connect.u8(3); connect.u32(0x314E4B59); connect.raw(crypto::generateKeyPair().pub);
        for (int i = 0; i < 16; ++i) connect.u8(static_cast<std::uint8_t>(rng()));
        for (int i = 0; i < 60; ++i) connect.u8(static_cast<std::uint8_t>(rng()));
        attacker.send(target, connect.bytes());
        // Forged data and disconnect from an address the server has no peer for.
        std::vector<std::uint8_t> forged(64, 0xAB); forged[0] = 6;
        attacker.send(target, forged);
        forged[0] = 7;
        attacker.send(target, forged);
        pump(server, nullptr, 50);
        std::size_t replyBytes = 0;
        while (auto d = attacker.receive()) replyBytes += d->data.size();
        check(server.peerCount() == 0 && !server.poll().has_value(), "garbage, forged data and forged disconnects create no peer and no event");
        std::printf("       server answered %zu bytes to %d hostile datagrams\n", replyBytes, 303);
        check(replyBytes < 100 * 53, "replies are only small challenges, never larger than the request");
    }

    // ---- 5. A man in the middle that duplicates and corrupts datagrams.
    {
        Session server{{}}, client{{}};
        server.listen(0);
        UdpSocket proxy;   // client talks to the proxy, the proxy to the server
        proxy.open(0);
        UdpSocket proxyUp;
        proxyUp.open(0);
        client.connect(Endpoint::loopback(proxy.localPort()), "mitm", clockNow);
        Endpoint clientSide{};
        std::mt19937 rng{7};
        std::size_t tampered = 0, duplicated = 0;
        const auto relay = [&] {
            while (auto d = proxy.receive()) {
                clientSide = d->from;
                auto data = d->data;
                // Handshake datagrams pass untouched (corrupting them only delays the connect).
                if (data[0] >= 6 && rng() % 8 == 0) { data[data.size() / 2] ^= 0x40; ++tampered; }
                proxyUp.send(Endpoint::loopback(server.port()), data);
                if (rng() % 4 == 0) { proxyUp.send(Endpoint::loopback(server.port()), data); ++duplicated; }
            }
            while (auto d = proxyUp.receive()) {
                auto data = d->data;
                if (data[0] >= 6 && rng() % 8 == 0) { data[data.size() / 2] ^= 0x01; ++tampered; }
                proxy.send(clientSide, data);
                if (rng() % 4 == 0) { proxy.send(clientSide, data); ++duplicated; }
            }
        };
        bool up = false;
        for (int i = 0; i < 800 && !up; ++i) {
            pump(server, &client, 1); relay();
            while (auto e = client.poll()) if (e->type == SessionEvent::Type::Connected) up = true;
            while (server.poll()) {}
        }
        check(up, "connects through the proxy");
        std::uint32_t sent = 0;
        std::uint32_t next = 0; bool ordered = true; bool disconnected = false;
        for (int i = 0; i < 6000 && next < 200; ++i) {
            if (sent < 200) { ByteWriter w; w.u32(sent++); client.send(kServerPeer, w.bytes(), true); }   // a steady trickle, so many datagrams
            pump(server, &client, 1); relay();
            while (auto e = server.poll()) {
                if (e->type == SessionEvent::Type::Message) { ByteReader r{e->data}; if (r.u32() != next) ordered = false; ++next; }
                if (e->type == SessionEvent::Type::Disconnected) disconnected = true;
            }
            while (client.poll()) {}
        }
        std::printf("       proxy tampered %zu and duplicated %zu datagrams\n", tampered, duplicated);
        check(tampered > 0 && duplicated > 0, "the proxy really did interfere");
        check(next == 200 && ordered && !disconnected, "corrupted datagrams are discarded, duplicates ignored, every message arrives exactly once");
    }

    // ---- 6. Malformed bodies at the Connection layer: decompression bombs and lies about acks.
    {
        const auto feed = [](Connection &c, const std::function<void(ByteWriter &)> &build) {
            ByteWriter w; build(w);
            return c.receivePacket(1.0, w.bytes());
        };
        Connection a;
        check(!feed(a, [](ByteWriter &w) { w.u16(0); w.u8(2 | 8); w.u16(0); ByteWriter p; p.varint(1ull << 40); p.raw(std::vector<std::uint8_t>(8, 1)); w.varint(p.size()); w.raw(p.bytes()); }),
              "a compressed message declaring 1 TB is refused");
        Connection b;
        check(!feed(b, [](ByteWriter &w) { w.u16(0); w.u8(1 | 8); ByteWriter p; p.varint(100u << 20); p.raw(std::vector<std::uint8_t>(8, 1)); w.varint(p.size()); w.raw(p.bytes()); }),
              "an unreliable message declaring 100 MB is refused");
        Connection c;
        check(!feed(c, [](ByteWriter &w) { w.u16(5); }), "an ack for packets never sent is refused");
        Connection d;
        check(!feed(d, [](ByteWriter &w) { w.u16(0); w.u8(0xF0); }), "unknown flag bits are refused");
        Connection e;
        check(!feed(e, [](ByteWriter &w) { w.u16(0); w.u8(1 | 8); ByteWriter p; p.varint(500); p.raw(std::vector<std::uint8_t>(30, 0xFF)); w.varint(p.size()); w.raw(p.bytes()); }),
              "a compressed block that does not decode to its declared size is refused");
    }

    std::printf(failures == 0 ? "net ok\n" : "net FAILED (%d)\n", failures);
    return failures == 0 ? 0 : 1;
}
