#include "engine/net/session.hxx"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace york::engine::net {
    // Handshake (the server keeps NO state until step 3 is proven):
    //   1. client -> Hello      [client public key] padded to 128 B, so the reply is never bigger
    //   2. server -> Challenge  [server public key, cookie = MAC(secret, source address, client key, time)]
    //   3. client -> Connect    [client key, cookie, sealed: protocol, game, name]
    //   4. server -> Accept     [sealed: peer id]    or    Reject [sealed: reason]
    // After that every datagram is [kind][u16 counter][AEAD(ciphertext + 16 B tag)], with the counter
    // in the nonce and a replay window on the receiver. A spoofed source address never receives a
    // cookie, a forged or replayed packet fails authentication, and nothing is parsed before that.
    namespace {
        constexpr std::uint32_t kMagic = 0x314E4B59;   // "YKN1"
        enum Kind : std::uint8_t {
            kHello = 1, kChallenge = 2, kConnect = 3, kAccept = 4, kReject = 5, kPacket = 6, kDisconnect = 7,
            kDiscoverRequest = 8, kDiscoverReply = 9,
        };
        constexpr std::size_t kHelloBytes = 128;
        constexpr std::size_t kPacketHeader = 3;   // kind + u16 counter
        constexpr double kCookieBucketSeconds = 30.0;

        std::uint64_t endpointKey(const Endpoint &e) { return (static_cast<std::uint64_t>(e.address) << 16) | e.port; }

        ByteWriter header(const Kind kind) {
            ByteWriter out;
            out.u8(kind);
            return out;
        }
        ByteWriter magicHeader(const Kind kind) {
            ByteWriter out = header(kind);
            out.u32(kMagic);
            return out;
        }
        crypto::Key readKey(ByteReader &in) {
            crypto::Key key{};
            const auto bytes = in.raw(key.size());
            if (in.ok())
                std::memcpy(key.data(), bytes.data(), key.size());
            return key;
        }
        void writeKey(ByteWriter &out, const crypto::Key &key) { out.raw(key); }
    }

    Session::Session(Config config) : config_{std::move(config)} {}

    Session::~Session() { shutdown("closed"); }

    bool Session::listen(const std::uint16_t port) {
        shutdown("restart");
        if (!socket_.open(port))
            return false;
        state_ = State::Listening;
        localPeer_ = kHostPlayer;
        serverKeys_ = config_.serverSecretKey ? crypto::keyPairFromSecret(*config_.serverSecretKey) : crypto::generateKeyPair();
        serverPub_ = serverKeys_.pub;
        crypto::randomBytes(cookieSecret_);
        return true;
    }

    bool Session::connect(const Endpoint server, const std::string &playerName, const double now) {
        shutdown("restart");
        if (!socket_.open(0))
            return false;
        state_ = State::Connecting;
        serverEndpoint_ = server;
        playerName_ = playerName;
        clientKeys_ = crypto::generateKeyPair();
        haveChallenge_ = false;
        connectStarted_ = now;
        lastConnectSend_ = -1.0;
        clientNow_ = now;
        return true;
    }

    void Session::shutdown(const std::string &reason) {
        if (state_ == State::Listening || state_ == State::Connected) {
            for (auto &[id, peer] : peers_) {
                ByteWriter body;
                body.string(reason);
                sealAndSend(peer, kDisconnect, body.bytes());
            }
        }
        peers_.clear();
        byEndpoint_.clear();
        events_.clear();
        socket_.close();
        discoverySocket_.close();
        probeSocket_.close();
        found_.clear();
        crypto::wipe(clientKeys_.secret);
        crypto::wipe(serverKeys_.secret);
        crypto::wipe(sessionKeys_.clientToServer);
        crypto::wipe(sessionKeys_.serverToClient);
        state_ = State::Idle;
    }

    std::vector<PeerId> Session::peers() const {
        std::vector<PeerId> ids;
        ids.reserve(peers_.size());
        for (const auto &[id, peer] : peers_)
            ids.push_back(id);
        std::ranges::sort(ids);
        return ids;
    }

    double Session::pingSeconds(const PeerId peer) const {
        const auto it = peers_.find(peer);
        return it != peers_.end() ? it->second.link.roundTripSeconds() : 0.0;
    }

    std::string Session::peerAddress(const PeerId peer) const {
        const auto it = peers_.find(peer);
        return it != peers_.end() ? it->second.endpoint.toString() : std::string{};
    }

    void Session::transmit(const Endpoint to, const std::vector<std::uint8_t> &bytes) {
        if (loss_ > 0.0f && std::uniform_real_distribution<float>{0.0f, 1.0f}(lossRng_) < loss_)
            return;
        socket_.send(to, bytes);
    }

    // [kind][u16 counter low bits][sealed body]; the header is the associated data.
    void Session::sealAndSend(Peer &peer, const std::uint8_t kind, const std::span<const std::uint8_t> body) {
        const std::uint64_t counter = peer.sendCounter++;
        ByteWriter out;
        out.u8(kind);
        out.u16(static_cast<std::uint16_t>(counter));
        const auto sealed = crypto::seal(peer.sendKey, kind, state_ == State::Connected, counter,
                                         std::span<const std::uint8_t>{out.bytes()}.first(kPacketHeader), body);
        out.raw(sealed);
        transmit(peer.endpoint, out.bytes());
    }

    bool Session::send(const PeerId to, const std::span<const std::uint8_t> data, const bool reliable) {
        const auto it = peers_.find(to);
        if (it == peers_.end())
            return false;
        if (reliable)
            return it->second.link.sendReliable(data);
        it->second.link.sendUnreliable(data);
        return true;
    }

    void Session::broadcast(const std::span<const std::uint8_t> data, const bool reliable, const PeerId except) {
        for (auto &[id, peer] : peers_) {
            if (id == except)
                continue;
            if (reliable)
                peer.link.sendReliable(data);
            else
                peer.link.sendUnreliable(data);
        }
    }

    void Session::kick(const PeerId peer, const std::string &reason) { drop(peer, reason, true); }

    void Session::drop(const PeerId id, const std::string &reason, const bool notifyPeer) {
        const auto it = peers_.find(id);
        if (it == peers_.end())
            return;
        if (notifyPeer) {
            ByteWriter body;
            body.string(reason);
            // One datagram is all the peer would ever get, so say it three times (each under its own counter).
            for (int copy = 0; copy < 3; ++copy) sealAndSend(it->second, kDisconnect, body.bytes());
        }
        byEndpoint_.erase(endpointKey(it->second.endpoint));
        crypto::wipe(it->second.sendKey);
        crypto::wipe(it->second.recvKey);
        peers_.erase(it);
        events_.push_back({.type = SessionEvent::Type::Disconnected, .peer = id, .reason = reason});
        if (state_ == State::Connected && id == kServerPeer)
            state_ = State::Idle;
    }

    std::optional<SessionEvent> Session::poll() {
        if (events_.empty())
            return std::nullopt;
        SessionEvent event = std::move(events_.front());
        events_.pop_front();
        return event;
    }

    bool Session::allowHandshake(const double now) {
        if (now - handshakeWindowStart_ >= 1.0) { handshakeWindowStart_ = now; handshakesInWindow_ = 0; }
        return ++handshakesInWindow_ <= config_.handshakesPerSecond;
    }

    std::array<std::uint8_t, 16> Session::cookieFor(const Endpoint &from, const crypto::Key &clientPub,
                                                    const std::uint32_t bucket) const {
        ByteWriter data;
        data.u32(from.address);
        data.u16(from.port);
        data.raw(clientPub);
        data.u32(bucket);
        return crypto::mac16(cookieSecret_, data.bytes());
    }

    // Step 1 -> 2. Costs the server one keyed hash and keeps nothing.
    void Session::handleHello(const double now, const Endpoint &from, ByteReader &in) {
        if (state_ != State::Listening || !allowHandshake(now))
            return;
        const std::uint32_t magic = in.u32();
        const std::uint32_t protocol = in.u32();
        const crypto::Key clientPub = readKey(in);
        (void) protocol;
        if (!in.ok() || magic != kMagic)
            return;
        const auto bucket = static_cast<std::uint32_t>(std::floor(now / kCookieBucketSeconds));
        const auto cookie = cookieFor(from, clientPub, bucket);
        ByteWriter out = magicHeader(kChallenge);
        writeKey(out, serverPub_);
        out.raw(cookie);
        transmit(from, out.bytes());
    }

    // Step 3 -> 4: the cookie proves the source address is real, then the key
    // exchange (the expensive part) runs, then the sealed request is read.
    void Session::handleConnect(const double now, const Endpoint &from, const std::span<const std::uint8_t> datagram,
                                ByteReader &in) {
        if (state_ != State::Listening || !allowHandshake(now))
            return;
        const std::uint32_t magic = in.u32();
        const crypto::Key clientPub = readKey(in);
        const auto cookie = in.raw(16);
        if (!in.ok() || magic != kMagic)
            return;
        const std::size_t headerSize = datagram.size() - in.remaining();
        const auto sealed = in.raw(in.remaining());

        const auto existing = byEndpoint_.find(endpointKey(from));
        if (existing != byEndpoint_.end()) {
            // A retransmitted Connect from a peer we accepted: say yes again (our Accept was lost).
            // The reply is sealed, so it reveals nothing, and it is smaller than the request.
            Peer &peer = peers_.at(existing->second);
            if (peer.clientPub == clientPub) {
                ByteWriter body;
                body.u32(peer.id);
                ByteWriter out = header(kAccept);
                out.raw(crypto::seal(peer.sendKey, kAccept, false, 0, {}, body.bytes()));
                transmit(from, out.bytes());
            }
            return;
        }

        const auto bucket = static_cast<std::uint32_t>(std::floor(now / kCookieBucketSeconds));
        bool valid = false;
        for (const std::uint32_t b : {bucket, bucket - 1})
            valid = crypto::equal16(cookieFor(from, clientPub, b), cookie) || valid;
        if (!valid) {
            // Stale or forged cookie: hand out a fresh challenge, nothing else.
            ByteWriter out = magicHeader(kChallenge);
            writeKey(out, serverPub_);
            out.raw(cookieFor(from, clientPub, bucket));
            transmit(from, out.bytes());
            return;
        }
        const auto keys = crypto::deriveSessionKeys(serverKeys_.secret, clientPub, serverPub_, false);
        if (!keys)
            return;
        const auto plain = crypto::open(keys->clientToServer, kConnect, true, 0,
                                        datagram.first(headerSize), sealed);
        if (!plain)
            return;   // not from the holder of clientPub's secret key
        ByteReader request{*plain};
        const std::uint32_t protocol = request.u32();
        const std::string game = request.string(64);
        const std::string name = request.string(64);
        if (!request.ok())
            return;

        const auto reply = [&](const Kind kind, const std::vector<std::uint8_t> &body) {
            const auto sealedReply = crypto::seal(keys->serverToClient, kind, false, 0,
                                                  std::span<const std::uint8_t>{}, body);
            ByteWriter out = header(kind);
            out.raw(sealedReply);
            transmit(from, out.bytes());
        };
        const auto reject = [&](const std::string &why) {
            ByteWriter body;
            body.string(why);
            reply(kReject, body.bytes());
        };
        if (game != config_.gameId || protocol != config_.protocol)
            return reject("version mismatch");
        if (peers_.size() + 1 >= config_.maxPeers)   // +1: the host's own player
            return reject("server full");
        unsigned sameAddress = 0;
        for (const auto &[id, other] : peers_)
            sameAddress += other.endpoint.address == from.address ? 1u : 0u;
        if (sameAddress >= config_.maxPerAddress)
            return reject("too many connections from this address");

        Peer peer;
        peer.id = nextPeerId_++;
        peer.endpoint = from;
        peer.name = name;
        peer.clientPub = clientPub;
        peer.sendKey = keys->serverToClient;
        peer.recvKey = keys->clientToServer;
        peer.link.touch(now);
        peer.windowStart = now;
        ByteWriter body;
        body.u32(peer.id);
        reply(kAccept, body.bytes());
        const PeerId id = peer.id;
        byEndpoint_[endpointKey(from)] = id;
        peers_.emplace(id, std::move(peer));
        events_.push_back({.type = SessionEvent::Type::Connected, .peer = id, .playerName = name});
    }

    // Client: the server's answer to Hello. Check the pinned key, derive keys, send Connect.
    void Session::handleChallenge(const double now, const Endpoint &from, ByteReader &in) {
        if (state_ != State::Connecting || !(from == serverEndpoint_) || haveChallenge_)
            return;
        const std::uint32_t magic = in.u32();
        const crypto::Key serverPub = readKey(in);
        const auto cookie = in.raw(16);
        if (!in.ok() || magic != kMagic)
            return;
        if (config_.pinnedServerKey && *config_.pinnedServerKey != serverPub) {
            state_ = State::Idle;
            socket_.close();
            events_.push_back({.type = SessionEvent::Type::ConnectFailed, .reason = "server key does not match the pinned key"});
            return;
        }
        const auto keys = crypto::deriveSessionKeys(clientKeys_.secret, clientKeys_.pub, serverPub, true);
        if (!keys)
            return;
        sessionKeys_ = *keys;
        serverPub_ = serverPub;
        std::memcpy(cookie_.data(), cookie.data(), cookie_.size());
        haveChallenge_ = true;
        lastConnectSend_ = -1.0;   // send Connect right away
        (void) now;
    }

    // Client: sealed Accept / Reject from the server (counter 0, no header AAD).
    void Session::handleHandshakeReply(const double now, const Endpoint &from, const std::uint8_t kind,
                                       const std::span<const std::uint8_t> datagram) {
        if (state_ != State::Connecting || !haveChallenge_ || !(from == serverEndpoint_) || datagram.size() < 1)
            return;
        const auto plain = crypto::open(sessionKeys_.serverToClient, kind, false, 0, {}, datagram.subspan(1));
        if (!plain)
            return;
        ByteReader in{*plain};
        if (kind == kReject) {
            const std::string reason = in.string(128);
            state_ = State::Idle;
            socket_.close();
            events_.push_back({.type = SessionEvent::Type::ConnectFailed, .reason = in.ok() ? reason : "rejected"});
            return;
        }
        const std::uint32_t peerId = in.u32();
        if (!in.ok())
            return;
        localPeer_ = peerId;
        Peer server;
        server.id = kServerPeer;
        server.endpoint = serverEndpoint_;
        server.sendKey = sessionKeys_.clientToServer;
        server.recvKey = sessionKeys_.serverToClient;
        server.link.touch(now);
        server.windowStart = now;
        peers_.emplace(kServerPeer, std::move(server));
        byEndpoint_[endpointKey(serverEndpoint_)] = kServerPeer;
        state_ = State::Connected;
        events_.push_back({.type = SessionEvent::Type::Connected, .peer = kServerPeer});
    }

    void Session::handlePacket(const double now, const Endpoint &from, const std::uint8_t kind,
                               const std::span<const std::uint8_t> datagram) {
        // The sender is identified by its address alone; authentication decides if it is real.
        const auto found = byEndpoint_.find(endpointKey(from));
        if (found == byEndpoint_.end() || datagram.size() < kPacketHeader + crypto::kTagBytes)
            return;
        const PeerId id = found->second;
        Peer &peer = peers_.at(id);
        const bool server = state_ == State::Listening;
        if (now - peer.windowStart >= 1.0) { peer.windowStart = now; peer.windowBytes = 0; }
        peer.windowBytes += datagram.size();
        if (server && peer.windowBytes > config_.maxIncomingBytesPerSecond)
            return drop(id, "flooding", true);

        std::uint16_t low = 0;
        std::memcpy(&low, datagram.data() + 1, sizeof low);
        const std::uint64_t counter = peer.replay.reconstruct(low);
        if (!peer.replay.fresh(counter))
            return;   // replayed, duplicated or ancient
        const auto plain = crypto::open(peer.recvKey, kind, server, counter, datagram.first(kPacketHeader),
                                        datagram.subspan(kPacketHeader));
        if (!plain)
            return;   // forged or corrupted: indistinguishable from noise, so it costs us nothing
        peer.replay.accept(counter);

        if (kind == kDisconnect) {
            ByteReader in{*plain};
            const std::string reason = in.string(128);
            return drop(id, in.ok() && !reason.empty() ? reason : "disconnected", false);
        }
        if (!peer.link.receivePacket(now, *plain))
            return drop(id, "protocol error", true);
        if (server) {
            peer.windowBytes += peer.link.decodedBytes() - peer.decodedSeen;
            peer.decodedSeen = peer.link.decodedBytes();
            if (peer.windowBytes > config_.maxIncomingBytesPerSecond)
                return drop(id, "flooding", true);
        }
        while (auto message = peer.link.takeMessage())
            events_.push_back({.type = SessionEvent::Type::Message, .peer = id, .reliable = message->reliable,
                               .data = std::move(message->data)});
    }

    void Session::handleDatagram(const double now, const UdpSocket::Datagram &datagram) {
        if (datagram.data.empty())
            return;
        const std::span<const std::uint8_t> bytes{datagram.data};
        ByteReader in{bytes};
        const auto kind = static_cast<Kind>(in.u8());
        switch (kind) {
            case kHello:
                // Hello must be padded, or it could be used to reflect traffic at a spoofed address.
                if (bytes.size() >= kHelloBytes)
                    handleHello(now, datagram.from, in);
                break;
            case kChallenge: handleChallenge(now, datagram.from, in); break;
            case kConnect: handleConnect(now, datagram.from, bytes, in); break;
            case kAccept:
            case kReject: handleHandshakeReply(now, datagram.from, kind, bytes); break;
            case kPacket:
            case kDisconnect: handlePacket(now, datagram.from, kind, bytes); break;
            case kDiscoverRequest: {
                const std::uint32_t magic = in.u32();
                const std::uint32_t protocol = in.u32();
                const std::string game = in.string(64);
                if (!in.ok() || magic != kMagic || state_ != State::Listening || game != config_.gameId ||
                    protocol != config_.protocol)
                    break;
                // LAN-only and cheap, but still bounded: replies are bigger than requests.
                if (now - discoveryWindowStart_ >= 1.0) { discoveryWindowStart_ = now; discoveryInWindow_ = 0; }
                if (++discoveryInWindow_ > 20)
                    break;
                ByteWriter out = magicHeader(kDiscoverReply);
                out.string(config_.gameId);
                out.string(config_.hostName);
                out.string(config_.info);
                out.u16(socket_.localPort());
                out.u8(static_cast<std::uint8_t>(std::min(playerCount_, 255u)));
                out.u8(static_cast<std::uint8_t>(std::min(config_.maxPeers, 255u)));
                writeKey(out, serverPub_);
                // The reply goes from the discovery socket back to the asker.
                discoverySocket_.send(datagram.from, out.bytes());
                break;
            }
            default: break;
        }
    }

    bool Session::respondToDiscovery(const std::uint16_t port) {
        return discoverySocket_.open(port, false, true);
    }

    void Session::setHostInfo(std::string name, std::string info) {
        config_.hostName = std::move(name);
        config_.info = std::move(info);
    }

    bool Session::beginDiscovery(const double now, const std::uint16_t port) {
        found_.clear();
        if (!probeSocket_.isOpen() && !probeSocket_.open(0, true))
            return false;
        probeStarted_ = now;
        ByteWriter out = magicHeader(kDiscoverRequest);
        out.u32(config_.protocol);
        out.string(config_.gameId);
        probeSocket_.send(Endpoint::broadcast(port), out.bytes());
        // Hosts on this very machine do not always see the broadcast.
        probeSocket_.send(Endpoint::loopback(port), out.bytes());
        return true;
    }

    void Session::pumpDiscovery(const double now) {
        while (probeSocket_.isOpen()) {
            auto datagram = probeSocket_.receive();
            if (!datagram)
                break;
            ByteReader in{datagram->data};
            if (in.u8() != kDiscoverReply || in.u32() != kMagic)
                continue;
            HostInfo host;
            host.game = in.string(64);
            host.name = in.string(64);
            host.info = in.string(256);
            const std::uint16_t gamePort = in.u16();
            host.players = in.u8();
            host.maxPlayers = in.u8();
            host.publicKey = readKey(in);
            if (!in.ok() || host.game != config_.gameId)
                continue;
            host.endpoint = {datagram->from.address, gamePort};
            host.pingSeconds = std::max(now - probeStarted_, 0.0);
            const auto same = [&](const HostInfo &other) { return other.endpoint == host.endpoint; };
            if (std::ranges::none_of(found_, same))
                found_.push_back(std::move(host));
        }
    }

    void Session::update(const double now) {
        clientNow_ = now;
        pumpDiscovery(now);
        while (discoverySocket_.isOpen()) {
            auto datagram = discoverySocket_.receive();
            if (!datagram)
                break;
            handleDatagram(now, *datagram);
        }
        // Bounded per call: a flood of datagrams cannot starve the frame.
        for (int budget = 4096; budget > 0 && socket_.isOpen(); --budget) {
            auto datagram = socket_.receive();
            if (!datagram)
                break;
            handleDatagram(now, *datagram);
        }

        if (state_ == State::Connecting) {
            if (now - connectStarted_ > config_.connectTimeoutSeconds) {
                state_ = State::Idle;
                socket_.close();
                events_.push_back({.type = SessionEvent::Type::ConnectFailed, .reason = "no response from server"});
            } else if (now - lastConnectSend_ >= 0.25) {
                lastConnectSend_ = now;
                if (!haveChallenge_) {
                    ByteWriter out = magicHeader(kHello);
                    out.u32(config_.protocol);
                    writeKey(out, clientKeys_.pub);
                    std::vector<std::uint8_t> bytes = out.take();
                    bytes.resize(kHelloBytes, 0);
                    transmit(serverEndpoint_, bytes);
                } else {
                    ByteWriter request;
                    request.u32(config_.protocol);
                    request.string(config_.gameId);
                    request.string(playerName_);
                    ByteWriter out = magicHeader(kConnect);
                    writeKey(out, clientKeys_.pub);
                    out.raw(cookie_);
                    const auto sealed = crypto::seal(sessionKeys_.clientToServer, kConnect, true, 0, out.bytes(),
                                                     request.bytes());
                    out.raw(sealed);
                    transmit(serverEndpoint_, out.bytes());
                }
            }
            return;
        }
        if (state_ != State::Listening && state_ != State::Connected)
            return;

        // Flush every link, then reap the dead ones.
        std::vector<std::pair<PeerId, std::string>> dead;
        for (auto &[id, peer] : peers_) {
            while (auto body = peer.link.buildPacket(now, true))
                sealAndSend(peer, kPacket, *body);
            if (peer.link.overflowed())
                dead.emplace_back(id, "send backlog overflow");
            else if (now - peer.link.lastReceiveTime() > config_.timeoutSeconds)
                dead.emplace_back(id, "timed out");
        }
        for (const auto &[id, reason] : dead)
            drop(id, reason, true);
    }
}
