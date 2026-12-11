#ifndef YORK_ENGINE_NET_SESSION_HXX
#define YORK_ENGINE_NET_SESSION_HXX

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

#include "engine/net/connection.hxx"
#include "engine/net/crypto.hxx"
#include "engine/net/udp_socket.hxx"

namespace york::engine::net {
    // Who a message is from or for. The server itself is peer 0; the host's own
    // local player (a listen server) is peer 1; remote players follow.
    using PeerId = std::uint32_t;
    constexpr PeerId kServerPeer = 0;
    constexpr PeerId kHostPlayer = 1;

    constexpr std::uint16_t kDefaultGamePort = 47776;
    constexpr std::uint16_t kDefaultDiscoveryPort = 47777;

    struct SessionEvent {
        enum class Type { Connected, Disconnected, Message, ConnectFailed } type{Type::Message};
        PeerId peer{kServerPeer};
        bool reliable{true};
        std::vector<std::uint8_t> data;   // Message
        std::string reason;               // Disconnected / ConnectFailed
        std::string playerName;           // Connected (server side)
    };

    // A host found on the LAN.
    struct HostInfo {
        Endpoint endpoint;
        std::string game;
        std::string name;
        std::string info;
        std::uint8_t players{0};
        std::uint8_t maxPlayers{0};
        double pingSeconds{0.0};
        crypto::Key publicKey{};   // the host's key, for pinning on connect
    };

    // The sockets, handshake, timeouts and bookkeeping of one game link. A
    // process is either the server end (listen: many peers connect) or a client
    // end (connect: exactly one peer, the server, as kServerPeer). It only
    // moves bytes; what they mean is the replication layer's business.
    class Session {
    public:
        struct Config {
            // Both ends must agree on these or the handshake is refused.
            std::string gameId{"york"};
            std::uint32_t protocol{1};
            unsigned maxPeers{16};
            double timeoutSeconds{10.0};
            double connectTimeoutSeconds{5.0};
            // Shown to LAN discovery.
            std::string hostName{"York host"};
            std::string info;
            // A peer sending more than this per second is dropped: a client
            // does not get to flood the server.
            // Counted on bytes after decompression too, so a tiny packet that
            // expands to a lot cannot be used to burn the server's memory.
            std::size_t maxIncomingBytesPerSecond{1u << 20};
            // Connections per source address (stops one machine hogging every slot).
            unsigned maxPerAddress{8};
            // Handshake datagrams processed per second, all sources together (CPU bound).
            unsigned handshakesPerSecond{200};
            // Client end: if set, the server's public key must equal this, which is
            // what stops an on-path attacker impersonating the server. Servers
            // publish theirs via serverPublicKey(); a project/matchmaker hands it out.
            std::optional<crypto::Key> pinnedServerKey;
            // Server end: a stored identity, so clients can pin the same key across restarts. Fresh each start if unset.
            std::optional<crypto::Key> serverSecretKey;
        };

        explicit Session(Config config);
        ~Session();
        Session(const Session &) = delete;
        Session &operator=(const Session &) = delete;

        enum class State { Idle, Listening, Connecting, Connected };

        // Server end. Port 0 picks a free one (see port()). False if the port is taken.
        bool listen(std::uint16_t port);
        // Client end. The Connected / ConnectFailed event reports the result.
        bool connect(Endpoint server, const std::string &playerName, double now);
        // Says goodbye to everyone and closes the sockets.
        void shutdown(const std::string &reason = "closed");

        [[nodiscard]] State state() const noexcept { return state_; }
        [[nodiscard]] bool isListening() const noexcept { return state_ == State::Listening; }
        [[nodiscard]] std::uint16_t port() const noexcept { return socket_.localPort(); }
        // Server end: the key clients can pin. Client end: the key the server presented.
        [[nodiscard]] const crypto::Key &serverPublicKey() const noexcept { return serverPub_; }
        [[nodiscard]] const std::string &error() const noexcept { return socket_.error(); }
        // The id the server gave this client (client end), or kHostPlayer.
        [[nodiscard]] PeerId localPeer() const noexcept { return localPeer_; }
        // Server end: the next unused id (the host's own player is kHostPlayer).
        [[nodiscard]] std::vector<PeerId> peers() const;
        [[nodiscard]] bool hasPeer(PeerId peer) const { return peers_.contains(peer); }
        [[nodiscard]] double pingSeconds(PeerId peer) const;
        [[nodiscard]] std::string peerAddress(PeerId peer) const;
        // Wire bytes (after compression, before the 19-byte datagram header and tag) per peer.
        [[nodiscard]] std::uint64_t bytesSent(PeerId peer) const { auto it = peers_.find(peer); return it == peers_.end() ? 0 : it->second.link.bytesSent(); }
        [[nodiscard]] std::uint64_t bytesReceived(PeerId peer) const { auto it = peers_.find(peer); return it == peers_.end() ? 0 : it->second.link.bytesReceived(); }
        [[nodiscard]] unsigned peerCount() const noexcept { return static_cast<unsigned>(peers_.size()); }
        void setPlayerCount(const unsigned playersIncludingHost) noexcept { playerCount_ = playersIncludingHost; }

        // Pumps the sockets: reads datagrams, sends due packets, times out dead links.
        void update(double now);
        [[nodiscard]] std::optional<SessionEvent> poll();

        // `to` is a connected peer (server end) or kServerPeer (client end).
        bool send(PeerId to, std::span<const std::uint8_t> data, bool reliable);
        // Server end: every peer but `except`.
        void broadcast(std::span<const std::uint8_t> data, bool reliable, PeerId except = ~0u);
        void kick(PeerId peer, const std::string &reason);

        // ---- LAN discovery
        // Server end: answer discovery requests on `port` (many hosts per
        // machine are fine: replies carry each one's own game port).
        bool respondToDiscovery(std::uint16_t port = kDefaultDiscoveryPort);
        void setHostInfo(std::string name, std::string info);
        // Broadcasts a request; replies accumulate in discovered(). Call update() to collect them.
        bool beginDiscovery(double now, std::uint16_t port = kDefaultDiscoveryPort);
        [[nodiscard]] const std::vector<HostInfo> &discovered() const noexcept { return found_; }

        // Test hook: drop this fraction of outgoing datagrams.
        void setSimulatedLoss(const float fraction) noexcept { loss_ = fraction; }

    private:
        struct Peer {
            PeerId id{};
            Endpoint endpoint;
            std::string name;
            Connection link;
            crypto::Key sendKey{};
            crypto::Key recvKey{};
            crypto::Key clientPub{};
            std::uint64_t sendCounter{1};
            crypto::ReplayWindow replay;
            std::size_t windowBytes{0};
            double windowStart{0.0};
            std::uint64_t decodedSeen{0};
        };

        void handleDatagram(double now, const UdpSocket::Datagram &datagram);
        void handleHello(double now, const Endpoint &from, ByteReader &in);
        void handleConnect(double now, const Endpoint &from, std::span<const std::uint8_t> datagram, ByteReader &in);
        void handleChallenge(double now, const Endpoint &from, ByteReader &in);
        void handleHandshakeReply(double now, const Endpoint &from, std::uint8_t kind,
                                  std::span<const std::uint8_t> datagram);
        void handlePacket(double now, const Endpoint &from, std::uint8_t kind, std::span<const std::uint8_t> datagram);
        void sealAndSend(Peer &peer, std::uint8_t kind, std::span<const std::uint8_t> body);
        [[nodiscard]] std::array<std::uint8_t, 16> cookieFor(const Endpoint &from, const crypto::Key &clientPub,
                                                             std::uint32_t bucket) const;
        [[nodiscard]] bool allowHandshake(double now);
        void drop(PeerId id, const std::string &reason, bool notifyPeer);
        void transmit(Endpoint to, const std::vector<std::uint8_t> &bytes);
        void pumpDiscovery(double now);

        Config config_;
        State state_{State::Idle};
        UdpSocket socket_;
        std::unordered_map<PeerId, Peer> peers_;
        std::unordered_map<std::uint64_t, PeerId> byEndpoint_;
        PeerId nextPeerId_{kHostPlayer + 1};
        PeerId localPeer_{kHostPlayer};
        std::deque<SessionEvent> events_;
        std::mt19937 lossRng_{12345};
        float loss_{0.0f};
        unsigned playerCount_{1};

        // Server end: long-lived (per listen) key pair and the cookie MAC secret.
        crypto::KeyPair serverKeys_;
        crypto::Key cookieSecret_{};
        crypto::Key serverPub_{};
        double handshakeWindowStart_{0.0};
        unsigned handshakesInWindow_{0};
        double discoveryWindowStart_{0.0};
        unsigned discoveryInWindow_{0};

        // Client end handshake state.
        Endpoint serverEndpoint_;
        std::string playerName_;
        crypto::KeyPair clientKeys_;
        crypto::SessionKeys sessionKeys_;
        std::array<std::uint8_t, 16> cookie_{};
        bool haveChallenge_{false};
        double connectStarted_{0.0};
        double lastConnectSend_{-1.0};
        double clientNow_{0.0};

        // Discovery.
        UdpSocket discoverySocket_;     // server end: bound to the well-known port
        UdpSocket probeSocket_;         // client end: sends requests, reads replies
        std::vector<HostInfo> found_;
        double probeStarted_{0.0};
    };
}

#endif // YORK_ENGINE_NET_SESSION_HXX
