#ifndef YORK_ENGINE_NET_REPLICATOR_HXX
#define YORK_ENGINE_NET_REPLICATOR_HXX

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "engine/core/event.hxx"
#include "engine/net/schema.hxx"
#include "engine/net/session.hxx"
#include "engine/reflection/reflection.hxx"

namespace york::engine {
    class Instance;
    class World;
}

namespace york::engine::net {
    // How an instance is sent to clients. Auto streams by distance when streaming
    // is on; Always is never streamed out; Never stays on the server.
    enum class Replication : std::uint8_t { Auto, Always, Never };

    // Replicates the World to clients as DIFFERENCES. Creation and destruction are
    // reliable and rare; each property is sent only when it has changed since what
    // that client last received, discrete ones reliably, continuous ones (position,
    // velocity) unreliably, quantized and delta-coded, with one reliable resend when
    // they come to rest so a lost packet cannot leave an object in the wrong place.
    // The server decides what every client may see; a client never asks.
    class Replicator final : public InstanceCodec {
    public:
        static constexpr std::uint32_t kWorldId = 1;   // 0 is "nothing"
        using Context = std::function<reflection::PropertyContext()>;
        struct Outgoing { PeerId peer{}; bool reliable{true}; std::vector<std::uint8_t> data; };
        struct Stats { std::uint64_t entities{}, creates{}, destroys{}, propertyUpdates{}, bytesReliable{}, bytesUnreliable{}; };

        Replicator(World &world, Context context, std::function<bool(const Instance &)> excluded);
        ~Replicator() override;
        Replicator(const Replicator &) = delete;
        Replicator &operator=(const Replicator &) = delete;

        // ---- server -------------------------------------------------------------------
        void enableServer();
        void setStreaming(bool on, float enterRadius, float exitRadius);
        void setRate(float hz) noexcept { rate_ = hz; }
        void addClient(PeerId peer);
        void removeClient(PeerId peer);
        // Where the server says this client is looking from (their character, or a
        // clamped camera). Streaming is decided from here, never from the client.
        void setViewpoint(PeerId peer, glm::vec3 position);
        void setReplication(Instance &instance, Replication mode);
        [[nodiscard]] Replication replication(const Instance &instance) const;
        void tick(double now, std::vector<Outgoing> &out);
        [[nodiscard]] const Stats &stats() const noexcept { return stats_; }

        // ---- ownership ----------------------------------------------------------------
        // The owner simulates the instance and reports only its transform and velocity
        // (Position, Orientation, Velocity, AngularVelocity); the server validates every report
        // and replicates the result to everyone else. peer 0 clears. False if the instance is not
        // a replicated positional one.
        bool setOwner(Instance &instance, PeerId peer);
        [[nodiscard]] PeerId ownerOf(const Instance &instance) const;
        void setOwnerLimits(const float maxSpeed) noexcept { maxOwnerSpeed_ = maxSpeed; }
        enum class Report { Ok, Ignore, Strike };
        // One owner report (message type kOwner) from a client. Strike = malformed or dishonest.
        [[nodiscard]] Report applyReport(PeerId from, BitReader &in, double now);
        // A client's reported camera position, used only to decide what it is sent. Finite, rate-limited,
        // and clamped to within the streaming radius of the position the server last set for that player.
        [[nodiscard]] Report applyViewpoint(PeerId from, BitReader &in, double now);

        // ---- client -------------------------------------------------------------------
        // Applies one replication message. False if malformed.
        [[nodiscard]] bool apply(std::uint8_t messageType, BitReader &in);
        // The server telling this client it now owns (or no longer owns) an instance.
        [[nodiscard]] bool applyGrant(BitReader &in);
        // The owned instances' state, unreliably and only what changed, for the server to validate.
        void collectReports(double now, std::vector<Outgoing> &out);
        // Where this client is looking from, for the server's streaming. Unreliable, a few times a second.
        void collectViewpoint(double now, glm::vec3 position, std::vector<Outgoing> &out);
        [[nodiscard]] bool ownsAny() const;
        [[nodiscard]] bool isOwned(const Instance &instance) const;
        // A client simulates only what it owns: everything else the server sends is held kinematic.
        void setFreezeNonOwned(bool on);
        // Renders replicated motion about `delay` seconds in the past, between the updates received, so
        // 20 Hz updates look smooth. Call once per frame on a client.
        void interpolate(double now);
        void setClock(double now);   // before applying messages, so samples carry this frame's arrival time
        void setInterpolationDelay(const float seconds) noexcept { interpolationDelay_ = seconds; }

        // ---- shared -------------------------------------------------------------------
        [[nodiscard]] std::uint32_t idOf(const Instance *instance) const;
        // Is this instance part of what the server replicates (tracked and not opted out)?
        [[nodiscard]] bool isReplicated(const Instance &instance) const;
        [[nodiscard]] Instance *find(std::uint32_t id) const;
        // Hash of the replicable class/property tables: both ends must be the same build.
        [[nodiscard]] std::uint64_t layoutHash() const;
        [[nodiscard]] bool knownTo(PeerId peer, std::uint32_t id) const;
        // The host's own player shares the World, so it sees everything and is never replicated to.
        void setLocalPeer(PeerId peer) noexcept { localPeer_ = peer; }

        // InstanceCodec
        bool encodeable(std::uint32_t id, const std::string &className) const override;
        Decode decodeable(std::uint32_t id, const std::string &className) const override;
        // Which peer an in-progress decode is for (server side).
        void setDecodePeer(PeerId peer) noexcept { decodePeer_ = peer; }
        void setEncodePeer(PeerId peer) noexcept { encodePeer_ = peer; }

        static constexpr std::uint8_t kCreate = 3, kDestroy = 4, kUpdate = 5, kContinuous = 6, kOwner = 7;

    private:
        struct Entity;
        struct Client;
        class Impl;
        std::unique_ptr<Impl> impl_;
        float rate_{20.0f};
        float maxOwnerSpeed_{150.0f};
        float interpolationDelay_{0.1f};
        Stats stats_;
        PeerId localPeer_{0};
        PeerId decodePeer_{0};
        PeerId encodePeer_{0};
    };
}

#endif // YORK_ENGINE_NET_REPLICATOR_HXX
