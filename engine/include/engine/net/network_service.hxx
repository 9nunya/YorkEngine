#ifndef YORK_ENGINE_NET_NETWORK_SERVICE_HXX
#define YORK_ENGINE_NET_NETWORK_SERVICE_HXX

#include <cstdint>
#include <array>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "engine/core/event.hxx"
#include "engine/core/service.hxx"
#include "engine/diagnostics/debug_log.hxx"
#include "engine/net/replicator.hxx"
#include "engine/net/schema.hxx"
#include "engine/net/session.hxx"

namespace york::engine {
    // Roles. Standalone and Host run the server and the local player in one process
    // (Host also takes remote players); Server has no local player; Client has no
    // authority. In every role that has both halves, a packet still goes through the
    // same encode, decode and validation a network packet would, so a bug that only
    // shows up over the wire shows up in single-player too.
    class NetworkService final : public Service {
    public:
        enum class Role : std::uint8_t { Standalone, Server, Host, Client };
        enum class Kind : std::uint8_t { Event, Function };
        enum class Direction : std::uint8_t { ClientToServer, ServerToClient };

        struct PacketDef {
            std::string name;
            Kind kind{Kind::Event};
            Direction direction{Direction::ClientToServer};
            bool reliable{true};
            net::NetType args;
            net::NetType returns;           // Function
            unsigned maxPerSecond{60};      // per sender; more is dropped and counts as a strike
        };

        struct Config {
            Role role{Role::Standalone};
            std::string project{"york"};
            std::uint16_t port{net::kDefaultGamePort};
            net::Endpoint server;           // Client
            std::string playerName{"Player"};
            unsigned maxPlayers{16};
            bool streaming{false};
            float streamEnter{300.0f};
            float streamExit{360.0f};
            float replicationHz{20.0f};
            bool lanDiscovery{true};
            std::string lobby;              // Host: shown to LAN discovery (HostInfo::info), to tell games apart
            std::optional<std::array<std::uint8_t, 32>> serverSecret;     // Server/Host: a stored identity
            std::optional<std::array<std::uint8_t, 32>> pinnedServerKey;  // Client: refuse any other server
        };

        struct Player { net::PeerId id{}; std::string name; std::deque<double> strikes; };
        struct Result { bool ok{true}; std::string error; };
        using InvokeDone = std::function<void(bool ok, net::NetValue value, const std::string &error)>;

        NetworkService(World &world, net::Replicator::Context context, std::function<bool(const Instance &)> excluded);
        ~NetworkService() override;

        // ---- packets: declare before start() ------------------------------------------------
        Result definePacket(PacketDef def);
        [[nodiscard]] int packetId(const std::string &name) const;       // -1 if unknown
        [[nodiscard]] const PacketDef &packet(int id) const { return packets_.at(static_cast<std::size_t>(id)); }
        [[nodiscard]] bool sealed() const noexcept { return sealed_; }

        // ---- lifecycle --------------------------------------------------------------------
        Result start(const Config &config, double now);
        void stop(const std::string &reason = "stopped");
        // Forgets every packet definition too, for a restarted game (editor Play, Stop, Play).
        void reset();
        [[nodiscard]] bool running() const noexcept { return running_; }
        // ---- changing role while the game runs (a menu's Host / Join / Leave) ---------------------
        // Packets keep their definitions; the World is not replicated (see replicateWorld), so a game that
        // uses these talks in packets. Each stops the current link first. Join returns at once; the
        // result is Connected or ConnectFailed.
        Result host(std::uint16_t port, const std::string &lobby);
        Result join(const std::string &address);
        // The name the next Host or Join goes by (the first is --name or "Player").
        void setPlayerName(std::string name) { config_.playerName = std::move(name); }
        void leave();
        // Before start only: whether the World is replicated at all (default yes).
        Result setReplicatesWorld(bool on);
        [[nodiscard]] bool replicatesWorld() const noexcept { return replicateWorld_; }
        // Looks for hosts of this game on the LAN; the answers collect over the next moments.
        bool findHosts();
        [[nodiscard]] const std::vector<net::HostInfo> &hosts() const noexcept;
        [[nodiscard]] bool linked() const noexcept;   // a client's link to its server is up
        // Receives and dispatches everything due; call once per frame before scripts.
        void update(double now);
        // The server's public key (hex), for clients to pin; empty until the network has started as a server.
        [[nodiscard]] std::string serverKeyHex() const;
        // Which half of the game this process is. Known from launch: the entry script asks `Net.IsServer()`
        // before it has declared its packets, i.e. before start() can run.
        void declareRole(const Role role) noexcept { if (!running_) config_.role = role; }
        [[nodiscard]] Role role() const noexcept { return config_.role; }
        [[nodiscard]] bool hasServer() const noexcept { return config_.role != Role::Client; }
        [[nodiscard]] bool hasLocalClient() const noexcept { return config_.role != Role::Server; }
        [[nodiscard]] bool isClientOnly() const noexcept { return config_.role == Role::Client; }
        [[nodiscard]] net::PeerId localPlayer() const noexcept { return localPlayer_; }
        [[nodiscard]] std::uint64_t schemaHash() const noexcept { return schemaHash_; }
        [[nodiscard]] std::uint16_t port() const { return session_ ? session_->port() : 0; }
        [[nodiscard]] const net::crypto::Key *serverKey() const { return session_ ? &session_->serverPublicKey() : nullptr; }

        // ---- sending (values are validated against the declared schema) ---------------------
        Result fireServer(int packet, const net::NetValue &args);
        Result fireClient(net::PeerId player, int packet, const net::NetValue &args);
        Result fireAllClients(int packet, const net::NetValue &args);
        Result invokeServer(int packet, const net::NetValue &args, InvokeDone done, double timeoutSeconds = 10.0);
        Result invokeClient(net::PeerId player, int packet, const net::NetValue &args, InvokeDone done, double timeoutSeconds = 10.0);

        // ---- receiving: the script bridge plugs in here ---------------------------------------
        std::function<void(int packet, net::PeerId from, net::NetValue &&args)> onEvent;
        // Fills `result` and returns true, or returns false with `error` (no handler / handler failed).
        std::function<bool(int packet, net::PeerId from, net::NetValue &&args, net::NetValue &result, std::string &error)> onInvoke;

        // ---- players ------------------------------------------------------------------------
        [[nodiscard]] const std::map<net::PeerId, Player> &players() const noexcept { return players_; }
        [[nodiscard]] double pingSeconds(net::PeerId player) const;
        // Server only. The reason is shown to the player.
        void kick(net::PeerId player, const std::string &reason);
        // Server only: where this player is looking from, for streaming.
        // Where this process's player is looking from (the camera), reported to the server for streaming.
        void setViewpointProvider(std::function<std::optional<glm::vec3>()> provider) { viewpointProvider_ = std::move(provider); }
        // Hands an instance's simulation to one player: they run its physics and report where it is;
        // the server checks every report and shows the result to everyone else. 0 takes it back.
        bool setNetworkOwner(Instance &instance, net::PeerId player);
        [[nodiscard]] net::PeerId networkOwner(const Instance &instance) const;
        [[nodiscard]] bool isReplicated(const Instance &instance) const;
        [[nodiscard]] bool ownsAnything() const;   // a client owns something, so it must simulate
        [[nodiscard]] bool ownsInstance(const Instance &instance) const;
        void setViewpoint(net::PeerId player, glm::vec3 position);

        Event<net::PeerId, std::string> PlayerAdded;      // id, name
        Event<net::PeerId, std::string> PlayerRemoving;   // id, reason
        Event<std::string, bool> Disconnected;            // reason, kicked (client side)
        Event<std::string> ConnectFailed;                 // reason (client side)
        Event<> Connected;                                // the link to the server is up (client side)
        Event<std::string> Failure;                       // errors worth showing the player

        [[nodiscard]] net::Replicator &replicator() noexcept { return *replicator_; }
        void setLog(DebugLog *log) noexcept { log_ = log; }

        struct Stats {
            std::uint64_t bytesSent{}, bytesReceived{};
            std::uint64_t packetsAccepted{}, packetsRejected{};
            double ping{};
            unsigned players{};
            net::Replicator::Stats replication;
        };
        [[nodiscard]] Stats stats() const;
        [[nodiscard]] std::string describe() const;

    private:
        struct Pending { net::PeerId peer{}; int packet{}; InvokeDone done; double deadline{}; };
        struct Bucket { double window{0}; unsigned count{0}; };

        void sealPackets();
        void route(net::PeerId from, bool fromClient, std::vector<std::uint8_t> &&bytes);
        void handleServerMessage(net::PeerId from, const std::vector<std::uint8_t> &bytes);
        void handleClientMessage(const std::vector<std::uint8_t> &bytes);
        void dispatchPacket(net::PeerId from, bool onServer, std::uint8_t type, net::BitReader &in);
        void strike(net::PeerId peer, const std::string &why);
        void send(net::PeerId to, bool toServer, std::vector<std::uint8_t> bytes, bool reliable);
        bool admit(net::PeerId peer, int packet);
        void log(LogLevel level, const std::string &text) { if (log_) log_->add(level, text); }
        [[nodiscard]] unsigned packetBits() const { return net::bitsFor(packets_.empty() ? 0 : packets_.size() - 1); }
        void addPlayer(net::PeerId id, const std::string &name);
        void removePlayer(net::PeerId id, const std::string &reason);
        void pumpSession(double now);

        World &world_;
        Config config_;
        std::vector<PacketDef> packets_;
        std::map<std::string, int> byName_;
        bool sealed_{false}, running_{false};
        // False: nothing in the World is replicated; the game talks in packets alone and every process
        // simulates what its own scripts made. Decided before start, and kept across role changes.
        bool replicateWorld_{true};
        std::uint64_t schemaHash_{0};
        std::unique_ptr<net::Replicator> replicator_;
        std::unique_ptr<net::Session> session_;
        std::unique_ptr<net::Session> finder_;   // LAN discovery while there is no link to ask with
        [[nodiscard]] std::string gameId() const;
        std::map<net::PeerId, Player> players_;
        // Who the instance codec should treat the other end of a message as. A client that lives in
        // this process (Standalone, Host) is the local player, whatever peer id the wire gave the sender.
        [[nodiscard]] net::PeerId codecPeer(const net::PeerId from, const bool onServer) const noexcept {
            return !onServer && hasServer() ? localPlayer_ : from;
        }
        net::PeerId localPlayer_{0};
        std::deque<std::vector<std::uint8_t>> localToServer_, localToClient_;
        // Client-to-server messages sent before the connection is up (a script firing at top level):
        // held, bounded, then flushed in order on Connected and dropped on ConnectFailed.
        struct Held { std::vector<std::uint8_t> bytes; bool reliable{}; };
        std::deque<Held> heldForServer_;
        std::function<std::optional<glm::vec3>()> viewpointProvider_;
        std::size_t heldBytes_{0};
        static constexpr std::size_t kMaxHeldMessages = 256, kMaxHeldBytes = 64 * 1024;
        std::map<std::pair<net::PeerId, int>, Bucket> buckets_;
        std::map<std::uint32_t, Pending> pending_;
        std::uint32_t nextRequest_{1};
        std::vector<net::PeerId> announce_;   // players to announce at the next update
        DebugLog *log_{nullptr};
        double now_{0};
        Stats counters_;
        bool announcedLocal_{false};
    };
}

#endif // YORK_ENGINE_NET_NETWORK_SERVICE_HXX
