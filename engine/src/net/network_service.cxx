#include "engine/net/network_service.hxx"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <sstream>

#include "engine/core/world/world.hxx"

namespace york::engine {
    using namespace net;

    namespace {
        enum : std::uint8_t { kEvent = 0, kInvoke = 1, kResponse = 2 };   // 3..6 are replication
        constexpr double kStrikeWindowSeconds = 20.0;
        constexpr std::size_t kMaxStrikes = 6;
        constexpr std::size_t kMaxReasonBytes = 100;

        std::string hex(const std::uint64_t v) { char b[20]; std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v)); return b; }

        // A reason is shown to the player: plain printable text, bounded.
        std::string cleanReason(const std::string &in) {
            std::string out;
            for (const unsigned char c : in) {
                if (out.size() >= kMaxReasonBytes) break;
                if (c >= 0x20 && c != 0x7F) out.push_back(static_cast<char>(c));
            }
            return out.empty() ? "No reason given" : out;
        }
    }

    NetworkService::NetworkService(World &world, Replicator::Context context, std::function<bool(const Instance &)> excluded)
        : Service{"NetworkService"}, world_{world},
          replicator_{std::make_unique<Replicator>(world, std::move(context), std::move(excluded))} {}

    NetworkService::~NetworkService() { stop("shutdown"); }

    NetworkService::Result NetworkService::definePacket(PacketDef def) {
        if (sealed_) return {false, "packets must be defined during startup, before the network starts"};
        if (def.name.empty() || def.name.size() > 48 ||
            !std::ranges::all_of(def.name, [](const unsigned char c) { return std::isalnum(c) || c == '_'; }))
            return {false, "packet names are 1-48 letters, digits or underscores"};
        if (byName_.contains(def.name)) return {false, "packet '" + def.name + "' is already defined"};
        if (def.args.kind != NetType::Kind::Struct) return {false, "packet arguments must be a table schema"};
        if (const auto why = validateType(def.args); !why.empty()) return {false, "packet '" + def.name + "': " + why};
        if (def.kind == Kind::Function)
            if (const auto why = validateType(def.returns); !why.empty()) return {false, "packet '" + def.name + "' return: " + why};
        byName_[def.name] = -1;
        packets_.push_back(std::move(def));
        return {};
    }

    int NetworkService::packetId(const std::string &name) const {
        const auto it = byName_.find(name);
        return it == byName_.end() ? -1 : it->second;
    }

    void NetworkService::sealPackets() {
        std::ranges::sort(packets_, {}, &PacketDef::name);   // ids are the same on both ends, whatever order modules ran in
        std::string text;
        for (std::size_t i = 0; i < packets_.size(); ++i) {
            const PacketDef &p = packets_[i];
            byName_[p.name] = static_cast<int>(i);
            text += p.name + "|" + std::to_string(static_cast<int>(p.kind)) + std::to_string(static_cast<int>(p.direction)) +
                    (p.reliable ? "r" : "u") + "|" + p.args.describe() + "|" +
                    (p.kind == Kind::Function ? p.returns.describe() : "") + ";";
        }
        schemaHash_ = hashString(text) ^ (replicator_->layoutHash() * 1099511628211ull);
        sealed_ = true;
    }

    std::string NetworkService::gameId() const { return "york-" + hex(hashString(config_.project) ^ schemaHash_); }

    NetworkService::Result NetworkService::start(const Config &config, const double now) {
        if (running_) return {false, "network already started"};
        config_ = config;
        now_ = now;
        sealPackets();
        Session::Config sc;
        // Two builds, or two games, with a different packet schema refuse each other at the handshake.
        sc.gameId = gameId();
        sc.info = config.lobby;
        sc.maxPeers = config.maxPlayers;
        sc.pinnedServerKey = config.pinnedServerKey;
        sc.serverSecretKey = config.serverSecret;
        sc.hostName = config.playerName + "'s game";
        if (config.role != Role::Standalone) session_ = std::make_unique<Session>(sc);

        if (config.role == Role::Standalone || config.role == Role::Host) {
            localPlayer_ = kHostPlayer;
            replicator_->setLocalPeer(kHostPlayer);
            addPlayer(kHostPlayer, config.playerName);
        }
        replicator_->setFreezeNonOwned(config.role == Role::Client);
        if (config.role != Role::Client) {
            replicator_->enableServer();
            replicator_->setStreaming(config.streaming, config.streamEnter, config.streamExit);
            replicator_->setRate(config.replicationHz);
        }
        if (config.role == Role::Server || config.role == Role::Host) {
            if (!session_->listen(config.port)) return {false, "cannot listen on port " + std::to_string(config.port) + ": " + session_->error()};
            if (config.lanDiscovery) (void) session_->respondToDiscovery();
            log(LogLevel::Network, "listening on port " + std::to_string(session_->port()));
        }
        if (config.role == Role::Client) {
            if (!session_->connect(config.server, config.playerName, now)) return {false, "cannot open a socket: " + session_->error()};
            log(LogLevel::Network, "connecting to " + config.server.toString());
        }
        running_ = true;
        return {};
    }

    void NetworkService::stop(const std::string &reason) {
        if (!running_ && !session_) return;
        if (session_ && hasServer())
            for (const auto &[id, player] : players_)
                if (id != localPlayer_) replicator_->removeClient(id);
        if (session_) session_->shutdown(reason);
        session_.reset();
        running_ = false;
        players_.clear();
        pending_.clear();
        localToServer_.clear();
        localToClient_.clear();
        heldForServer_.clear();
        heldBytes_ = 0;
    }

    NetworkService::Result NetworkService::host(const std::uint16_t port, const std::string &lobby) {
        if (!sealed_) return {false, "the network has not started yet"};
        Config c = config_;
        stop("restart");
        c.role = Role::Host;
        c.port = port == 0 ? net::kDefaultGamePort : port;
        c.lobby = lobby;
        return start(c, now_);
    }

    NetworkService::Result NetworkService::join(const std::string &address) {
        if (!sealed_) return {false, "the network has not started yet"};
        const auto colon = address.rfind(':');
        const std::string host = colon == std::string::npos ? address : address.substr(0, colon);
        std::uint16_t port = net::kDefaultGamePort;
        if (colon != std::string::npos) {
            try { port = static_cast<std::uint16_t>(std::stoi(address.substr(colon + 1))); }
            catch (...) { return {false, "bad port in '" + address + "'"}; }
        }
        const auto endpoint = net::Endpoint::resolve(host.empty() ? "127.0.0.1" : host, port);
        if (!endpoint) return {false, "cannot resolve '" + address + "'"};
        Config c = config_;
        stop("restart");
        c.role = Role::Client;
        c.server = *endpoint;
        return start(c, now_);
    }

    void NetworkService::leave() {
        if (!sealed_) return;
        Config c = config_;
        stop("left");
        c.role = Role::Standalone;
        (void) start(c, now_);
    }

    NetworkService::Result NetworkService::setReplicatesWorld(const bool on) {
        if (running_) return {false, "whether the World replicates is decided before the network starts"};
        replicateWorld_ = on;
        return {};
    }

    bool NetworkService::findHosts() {
        if (!sealed_) return false;
        if (!finder_) {
            Session::Config sc;
            sc.gameId = gameId();
            finder_ = std::make_unique<Session>(sc);
        }
        return finder_->beginDiscovery(now_);
    }

    const std::vector<net::HostInfo> &NetworkService::hosts() const noexcept {
        static const std::vector<net::HostInfo> none;
        return finder_ ? finder_->discovered() : none;
    }

    bool NetworkService::linked() const noexcept {
        return session_ && session_->state() == Session::State::Connected;
    }

    void NetworkService::reset() {
        stop("restart");
        packets_.clear();
        byName_.clear();
        sealed_ = false;
        schemaHash_ = 0;
        buckets_.clear();
        announce_.clear();
    }

    void NetworkService::addPlayer(const PeerId id, const std::string &name) {
        players_[id] = {id, name, {}};
        announce_.push_back(id);
    }

    void NetworkService::removePlayer(const PeerId id, const std::string &reason) {
        const auto it = players_.find(id);
        if (it == players_.end()) return;
        PlayerRemoving.fire(id, reason);
        for (auto p = pending_.begin(); p != pending_.end();) {
            if (p->second.peer == id) {
                auto done = std::move(p->second.done);
                p = pending_.erase(p);
                if (done) done(false, {}, "the player left");
            } else ++p;
        }
        players_.erase(id);
        std::erase_if(buckets_, [&](const auto &kv) { return kv.first.first == id; });
    }

    void NetworkService::send(const PeerId to, const bool toServer, std::vector<std::uint8_t> bytes, const bool reliable) {
        counters_.bytesSent += bytes.size();
        if (toServer) {
            if (hasServer()) localToServer_.push_back(std::move(bytes));
            else if (session_) {
                if (session_->state() == Session::State::Connecting) {
                    // Not connected yet: keep it (bounded) rather than lose it quietly.
                    if (heldForServer_.size() >= kMaxHeldMessages || heldBytes_ + bytes.size() > kMaxHeldBytes) {
                        log(LogLevel::Warning, "net: dropped a message sent before the connection was ready (queue full)");
                        return;
                    }
                    heldBytes_ += bytes.size();
                    heldForServer_.push_back({std::move(bytes), reliable});
                } else if (!session_->send(kServerPeer, bytes, reliable)) {
                    log(LogLevel::Warning, "net: a message to the server was not sent (not connected)");
                }
            }
        } else {
            if (to == kHostPlayer && hasLocalClient()) localToClient_.push_back(std::move(bytes));
            else if (session_) session_->send(to, bytes, reliable);
        }
    }

    // ---- sending -----------------------------------------------------------------------------
    namespace {
        bool badPacket(const NetworkService &s, const int id, NetworkService::Result &r) {
            if (id < 0 || static_cast<std::size_t>(id) >= 1000000 || !s.sealed()) { r = {false, "unknown packet"}; return true; }
            return false;
        }
    }

    NetworkService::Result NetworkService::fireServer(const int packet, const NetValue &args) {
        Result r;
        if (!running_ || !hasLocalClient()) return {false, "this process has no client to send from"};
        if (badPacket(*this, packet, r)) return r;
        const PacketDef &def = packets_.at(static_cast<std::size_t>(packet));
        if (def.kind != Kind::Event || def.direction != Direction::ClientToServer)
            return {false, "packet '" + def.name + "' is not a client-to-server event"};
        BitWriter w;
        w.write(kEvent, 3);
        w.write(static_cast<std::uint64_t>(packet), packetBits());
        replicator_->setEncodePeer(localPlayer_);
        if (auto c = encode(def.args, args, w, replicator_.get()); !c.ok) return {false, "'" + def.name + "': " + c.error};
        send(0, true, w.take(), def.reliable);
        return {};
    }

    NetworkService::Result NetworkService::fireClient(const PeerId player, const int packet, const NetValue &args) {
        Result r;
        if (!running_ || !hasServer()) return {false, "only the server can send to clients"};
        if (badPacket(*this, packet, r)) return r;
        const PacketDef &def = packets_.at(static_cast<std::size_t>(packet));
        if (def.kind != Kind::Event || def.direction != Direction::ServerToClient)
            return {false, "packet '" + def.name + "' is not a server-to-client event"};
        if (!players_.contains(player)) return {false, "that player is not connected"};
        BitWriter w;
        w.write(kEvent, 3);
        w.write(static_cast<std::uint64_t>(packet), packetBits());
        replicator_->setEncodePeer(player);
        if (auto c = encode(def.args, args, w, replicator_.get()); !c.ok) return {false, "'" + def.name + "': " + c.error};
        send(player, false, w.take(), def.reliable);
        return {};
    }

    NetworkService::Result NetworkService::fireAllClients(const int packet, const NetValue &args) {
        // Each client is checked on its own: an Instance one cannot see is skipped for that client only.
        Result last;
        std::vector<PeerId> ids;
        for (const auto &[id, p] : players_) ids.push_back(id);
        for (const PeerId id : ids) {
            Result r = fireClient(id, packet, args);
            if (!r.ok && r.error.find("not known to the receiver") == std::string::npos) return r;
        }
        return last;
    }

    NetworkService::Result NetworkService::invokeServer(const int packet, const NetValue &args, InvokeDone done, const double timeout) {
        Result r;
        if (!running_ || !hasLocalClient()) return {false, "this process has no client to send from"};
        if (badPacket(*this, packet, r)) return r;
        const PacketDef &def = packets_.at(static_cast<std::size_t>(packet));
        if (def.kind != Kind::Function || def.direction != Direction::ClientToServer)
            return {false, "packet '" + def.name + "' is not a client-to-server function"};
        std::uint32_t request = nextRequest_++ & 0xFFFF;
        while (pending_.contains(request)) request = nextRequest_++ & 0xFFFF;
        BitWriter w;
        w.write(kInvoke, 3);
        w.write(static_cast<std::uint64_t>(packet), packetBits());
        w.write(request, 16);
        replicator_->setEncodePeer(localPlayer_);
        if (auto c = encode(def.args, args, w, replicator_.get()); !c.ok) return {false, "'" + def.name + "': " + c.error};
        pending_[request] = {0, packet, std::move(done), now_ + timeout};
        send(0, true, w.take(), true);
        return {};
    }

    NetworkService::Result NetworkService::invokeClient(const PeerId player, const int packet, const NetValue &args, InvokeDone done, const double timeout) {
        Result r;
        if (!running_ || !hasServer()) return {false, "only the server can call a client"};
        if (badPacket(*this, packet, r)) return r;
        const PacketDef &def = packets_.at(static_cast<std::size_t>(packet));
        if (def.kind != Kind::Function || def.direction != Direction::ServerToClient)
            return {false, "packet '" + def.name + "' is not a server-to-client function"};
        if (!players_.contains(player)) return {false, "that player is not connected"};
        std::uint32_t request = nextRequest_++ & 0xFFFF;
        while (pending_.contains(request)) request = nextRequest_++ & 0xFFFF;
        BitWriter w;
        w.write(kInvoke, 3);
        w.write(static_cast<std::uint64_t>(packet), packetBits());
        w.write(request, 16);
        replicator_->setEncodePeer(player);
        if (auto c = encode(def.args, args, w, replicator_.get()); !c.ok) return {false, "'" + def.name + "': " + c.error};
        pending_[request] = {player, packet, std::move(done), now_ + timeout};
        send(player, false, w.take(), true);
        return {};
    }

    // ---- strikes and kicks --------------------------------------------------------------------
    void NetworkService::strike(const PeerId peer, const std::string &why) {
        ++counters_.packetsRejected;
        const auto it = players_.find(peer);
        if (it == players_.end()) return;
        if (peer == localPlayer_ && hasLocalClient()) {
            // The local player's own script broke the contract: loud, but never a kick.
            log(LogLevel::Error, "net: " + why);
            Failure.fire(why);
            return;
        }
        Player &player = it->second;
        player.strikes.push_back(now_);
        while (!player.strikes.empty() && now_ - player.strikes.front() > kStrikeWindowSeconds) player.strikes.pop_front();
        log(LogLevel::Warning, "net: " + player.name + ": " + why + " (strike " + std::to_string(player.strikes.size()) + "/" + std::to_string(kMaxStrikes) + ")");
        if (player.strikes.size() >= kMaxStrikes) kick(peer, "Sent too many invalid packets");
    }

    void NetworkService::kick(const PeerId player, const std::string &reason) {
        if (!hasServer() || !session_) return;
        if (player == kHostPlayer) { log(LogLevel::Warning, "net: the host cannot be kicked"); return; }
        if (!players_.contains(player)) return;
        const std::string clean = cleanReason(reason);
        log(LogLevel::Network, "kicked " + players_.at(player).name + ": " + clean);
        session_->kick(player, "Kicked: " + clean);   // the session raises Disconnected, which removes the player
    }

    bool NetworkService::setNetworkOwner(Instance &instance, const PeerId player) {
        if (!hasServer()) return false;
        if (player != 0 && !players_.contains(player)) return false;
        return replicator_->setOwner(instance, player);
    }
    PeerId NetworkService::networkOwner(const Instance &instance) const { return hasServer() ? replicator_->ownerOf(instance) : 0; }
    std::string NetworkService::serverKeyHex() const {
        return session_ && session_->isListening() ? net::crypto::toHex(session_->serverPublicKey()) : std::string{};
    }
    bool NetworkService::isReplicated(const Instance &instance) const { return running_ && replicator_->isReplicated(instance); }
    bool NetworkService::ownsAnything() const { return !hasServer() && replicator_->ownsAny(); }
    bool NetworkService::ownsInstance(const Instance &instance) const { return hasServer() ? replicator_->ownerOf(instance) == localPlayer_ : replicator_->isOwned(instance); }

    void NetworkService::setViewpoint(const PeerId player, const glm::vec3 position) { replicator_->setViewpoint(player, position); }

    bool NetworkService::admit(const PeerId peer, const int packet) {
        Bucket &b = buckets_[{peer, packet}];
        if (now_ - b.window >= 1.0) { b.window = now_; b.count = 0; }
        return ++b.count <= packets_[static_cast<std::size_t>(packet)].maxPerSecond;
    }

    // ---- receiving -----------------------------------------------------------------------------
    void NetworkService::handleServerMessage(const PeerId from, const std::vector<std::uint8_t> &bytes) {
        counters_.bytesReceived += bytes.size();
        BitReader in{bytes};
        const auto type = static_cast<std::uint8_t>(in.read(3));
        if (type == Replicator::kOwner) {
            // Owner reports and camera viewpoints share a message type, told apart by one bit.
            const bool viewpoint = in.read(1) != 0;
            if (!in.ok()) return strike(from, "sent a malformed ownership message");
            // Everything in them is validated by the replicator.
            switch (viewpoint ? replicator_->applyViewpoint(from, in, now_) : replicator_->applyReport(from, in, now_)) {
                case Replicator::Report::Ok: ++counters_.packetsAccepted; break;
                case Replicator::Report::Ignore: break;
                case Replicator::Report::Strike: strike(from, "sent an invalid ownership report"); break;
            }
            return;
        }
        if (!in.ok() || type > kResponse) return strike(from, "sent a message type clients may not send");
        dispatchPacket(from, true, type, in);
    }

    void NetworkService::handleClientMessage(const std::vector<std::uint8_t> &bytes) {
        counters_.bytesReceived += bytes.size();
        BitReader in{bytes};
        const auto type = static_cast<std::uint8_t>(in.read(3));
        if (!in.ok()) return;
        if (type == Replicator::kOwner) {
            if (!replicator_->applyGrant(in)) log(LogLevel::Error, "net: malformed ownership message from the server");
            return;
        }
        if (type >= Replicator::kCreate && type <= Replicator::kContinuous) {
            if (!replicator_->apply(type, in)) {
                log(LogLevel::Error, "net: malformed replication data from the server");
                Failure.fire("The server sent data this game could not understand.");
            }
            return;
        }
        if (type > kResponse) return;
        dispatchPacket(kServerPeer, false, type, in);
    }

    void NetworkService::dispatchPacket(const PeerId from, const bool onServer, const std::uint8_t type, BitReader &in) {
        const auto reject = [&](const std::string &why) {
            if (onServer) strike(from, why);
            else { ++counters_.packetsRejected; log(LogLevel::Error, "net: server packet rejected: " + why); }
        };
        if (type == kResponse) {
            const auto request = static_cast<std::uint32_t>(in.read(16));
            const auto status = static_cast<unsigned>(in.read(2));
            if (!in.ok()) return reject("truncated response");
            const auto it = pending_.find(request);
            if (it == pending_.end() || it->second.peer != (onServer ? from : 0)) return reject("answer to a call that was never made");
            Pending call = std::move(it->second);
            pending_.erase(it);
            if (status != 0) {
                static const char *reasons[] = {"", "no handler is connected", "the handler raised an error", "the call was rejected"};
                if (call.done) call.done(false, {}, reasons[status]);
                return;
            }
            const PacketDef &def = packets_[static_cast<std::size_t>(call.packet)];
            NetValue value;
            replicator_->setDecodePeer(codecPeer(from, onServer));
            const auto c = decode(def.returns, in, value, replicator_.get());
            if (c.gone) { if (call.done) call.done(false, {}, "the returned instance no longer exists"); return; }
            if (!c.ok) { if (call.done) call.done(false, {}, "invalid reply: " + c.error); return reject("'" + def.name + "' reply: " + c.error); }
            ++counters_.packetsAccepted;
            if (call.done) call.done(true, std::move(value), {});
            return;
        }
        const auto id = static_cast<int>(in.read(packetBits()));
        if (!in.ok() || id < 0 || static_cast<std::size_t>(id) >= packets_.size()) return reject("unknown packet id");
        const PacketDef &def = packets_[static_cast<std::size_t>(id)];
        const Direction expected = onServer ? Direction::ClientToServer : Direction::ServerToClient;
        if (def.direction != expected) return reject("'" + def.name + "' may not be sent in this direction");
        if ((type == kEvent) != (def.kind == Kind::Event)) return reject("'" + def.name + "' sent as the wrong kind");
        if (onServer && !admit(from, id)) return reject("'" + def.name + "' is being sent too fast");
        std::uint32_t request = 0;
        if (type == kInvoke) request = static_cast<std::uint32_t>(in.read(16));
        NetValue args;
        replicator_->setDecodePeer(codecPeer(from, onServer));
        const auto c = decode(def.args, in, args, replicator_.get());
        if (c.gone) {
            // Destroyed while the packet was in flight: nobody did anything wrong.
            if (type == kInvoke) {
                BitWriter w; w.write(kResponse, 3); w.write(request, 16); w.write(3, 2);
                send(from, !onServer, w.take(), true);
            }
            return;
        }
        if (!c.ok) {
            if (type == kInvoke) {
                BitWriter w; w.write(kResponse, 3); w.write(request, 16); w.write(3, 2);
                send(from, !onServer, w.take(), true);
            }
            return reject("'" + def.name + "': " + c.error);
        }
        ++counters_.packetsAccepted;
        if (type == kEvent) {
            if (onEvent) onEvent(id, from, std::move(args));
            return;
        }
        NetValue result;
        std::string error;
        BitWriter w;
        w.write(kResponse, 3);
        w.write(request, 16);
        if (!onInvoke || !onInvoke(id, from, std::move(args), result, error)) {
            w.write(onInvoke ? 2 : 1, 2);
            if (!error.empty()) log(LogLevel::Error, "net: " + def.name + ": " + error);
        } else {
            BitWriter body;
            replicator_->setEncodePeer(codecPeer(from, onServer));
            if (auto e = encode(def.returns, result, body, replicator_.get()); !e.ok) {
                log(LogLevel::Error, "net: '" + def.name + "' handler returned an invalid value: " + e.error);
                Failure.fire("A server function returned invalid data.");
                w.write(2, 2);
            } else {
                w.write(0, 2);
                BitReader r{body.data()};
                std::size_t left = body.bitCount();
                while (left > 0) { const unsigned n = static_cast<unsigned>(std::min<std::size_t>(left, 32)); w.write(r.read(n), n); left -= n; }
            }
        }
        send(from, !onServer, w.take(), true);
    }

    // ---- the frame -------------------------------------------------------------------------------
    void NetworkService::pumpSession(const double now) {
        session_->update(now);
        while (auto event = session_->poll()) {
            switch (event->type) {
                case SessionEvent::Type::Connected:
                    if (hasServer()) {
                        log(LogLevel::Network, event->playerName + " joined");
                        addPlayer(event->peer, event->playerName);
                        replicator_->addClient(event->peer);
                    } else {
                        localPlayer_ = session_->localPeer();
                        Connected.fire();
                        for (auto &held : heldForServer_) session_->send(kServerPeer, held.bytes, held.reliable);
                        heldForServer_.clear();
                        heldBytes_ = 0;
                        log(LogLevel::Network, "connected to the server as player " + std::to_string(localPlayer_));
                    }
                    break;
                case SessionEvent::Type::Disconnected:
                    if (hasServer()) {
                        log(LogLevel::Network, "player " + std::to_string(event->peer) + " left: " + event->reason);
                        replicator_->removeClient(event->peer);
                        removePlayer(event->peer, event->reason);
                    } else {
                        const bool kicked = event->reason.starts_with("Kicked: ");
                        const std::string text = kicked ? event->reason.substr(8) : event->reason;
                        log(LogLevel::Network, (kicked ? "kicked from the server: " : "disconnected: ") + text);
                        running_ = false;
                        Disconnected.fire(text, kicked);
                    }
                    break;
                case SessionEvent::Type::ConnectFailed:
                    log(LogLevel::Error, "connection failed: " + event->reason);
                    running_ = false;
                    heldForServer_.clear();
                    heldBytes_ = 0;
                    ConnectFailed.fire(event->reason);
                    break;
                case SessionEvent::Type::Message:
                    if (hasServer()) handleServerMessage(event->peer, event->data);
                    else handleClientMessage(event->data);
                    break;
            }
        }
    }

    void NetworkService::update(const double now) {
        if (!running_ && !(session_ != nullptr)) return;
        now_ = now;
        replicator_->setClock(now);
        if (finder_) finder_->update(now);
        if (session_) pumpSession(now);
        // The local player's half of the conversation, through the same decode path.
        for (int guard = 0; guard < 4096 && !localToServer_.empty(); ++guard) {
            auto bytes = std::move(localToServer_.front());
            localToServer_.pop_front();
            handleServerMessage(kHostPlayer, bytes);
        }
        for (int guard = 0; guard < 4096 && !localToClient_.empty(); ++guard) {
            auto bytes = std::move(localToClient_.front());
            localToClient_.pop_front();
            handleClientMessage(bytes);
        }
        for (auto it = pending_.begin(); it != pending_.end();) {
            if (it->second.deadline < now) {
                auto done = std::move(it->second.done);
                it = pending_.erase(it);
                if (done) done(false, {}, "timed out");
            } else ++it;
        }
        if (!announce_.empty()) {
            auto ids = std::move(announce_);
            announce_.clear();
            for (const PeerId id : ids)
                if (const auto it = players_.find(id); it != players_.end()) PlayerAdded.fire(id, it->second.name);
        }
        if (!hasServer()) replicator_->interpolate(now);
        if (!hasServer() && session_ && session_->state() == Session::State::Connected) {
            std::vector<Replicator::Outgoing> reports;
            replicator_->collectReports(now, reports);
            if (viewpointProvider_)
                if (const auto where = viewpointProvider_()) replicator_->collectViewpoint(now, *where, reports);
            for (auto &report : reports) {
                counters_.bytesSent += report.data.size();
                session_->send(kServerPeer, report.data, false);
            }
        }
        if (hasServer() && session_) {
            std::vector<Replicator::Outgoing> out;
            replicator_->tick(now, out);
            for (auto &message : out) {
                counters_.bytesSent += message.data.size();
                session_->send(message.peer, message.data, message.reliable);
            }
            session_->update(now);   // flush what was just queued
        } else if (session_) {
            session_->update(now);
        }
    }

    double NetworkService::pingSeconds(const PeerId player) const {
        if (!session_) return 0.0;
        return session_->pingSeconds(hasServer() ? player : kServerPeer);
    }

    NetworkService::Stats NetworkService::stats() const {
        Stats s;
        s.bytesSent = counters_.bytesSent;
        s.bytesReceived = counters_.bytesReceived;
        s.packetsAccepted = counters_.packetsAccepted;
        s.packetsRejected = counters_.packetsRejected;
        s.players = static_cast<unsigned>(players_.size());
        s.ping = session_ ? session_->pingSeconds(hasServer() ? kHostPlayer + 1 : kServerPeer) : 0.0;
        s.replication = replicator_->stats();
        return s;
    }

    std::string NetworkService::describe() const {
        std::ostringstream o;
        static const char *names[] = {"Standalone", "Dedicated server", "Host (server + player)", "Client"};
        o << "Role: " << names[static_cast<int>(config_.role)] << (running_ ? "" : "  (not running)") << "\n";
        if (session_ && hasServer()) o << "Listening on UDP port " << session_->port() << "\n";
        if (session_ && config_.role == Role::Client) o << "Server: " << config_.server.toString() << "   ping " << static_cast<int>(session_->pingSeconds(kServerPeer) * 1000) << " ms\n";
        o << "Schema: " << hex(schemaHash_).substr(0, 8) << "   packets defined: " << packets_.size() << "\n";
        o << "Sent " << counters_.bytesSent << " B   received " << counters_.bytesReceived << " B\n";
        o << "Packets accepted " << counters_.packetsAccepted << "   rejected " << counters_.packetsRejected << "\n";
        if (hasServer()) {
            o << "Players (" << players_.size() << "):\n";
            for (const auto &[id, p] : players_)
                o << "  " << id << "  " << p.name << (id == kHostPlayer && hasLocalClient() ? "  (local)" : "  " + std::to_string(static_cast<int>(pingSeconds(id) * 1000)) + " ms")
                  << (p.strikes.empty() ? "" : "  strikes " + std::to_string(p.strikes.size())) << "\n";
            const auto &r = replicator_->stats();
            o << "Replication: " << r.entities << " entities   created " << r.creates << "   destroyed " << r.destroys << "   property updates " << r.propertyUpdates << "\n"
              << "  sent reliable " << r.bytesReliable << " B   unreliable " << r.bytesUnreliable << " B\n";
        }
        return o.str();
    }
}
