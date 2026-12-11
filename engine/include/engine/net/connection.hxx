#ifndef YORK_ENGINE_NET_CONNECTION_HXX
#define YORK_ENGINE_NET_CONNECTION_HXX

#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <vector>

#include "engine/net/byte_stream.hxx"

namespace york::engine::net {
    // One peer's side of a link, independent of any socket: it turns messages
    // into packet bodies and packet bodies back into messages, so the same code
    // runs over UDP, a loopback queue in a test, or anything else.
    //
    // Two channels share each packet:
    //  - reliable, ordered: every message is resent until the peer's cumulative
    //    ack covers it, delivered exactly once and in order, and large payloads
    //    are split into fragments and reassembled;
    //  - unreliable: sent once, dropped if the packet is full (state updates:
    //    the next one supersedes it).
    //
    // Wire cost is kept tiny: a packet is a u16 ack plus messages, a reliable
    // message is 1 kind byte + u16 sequence + a varint length, an unreliable
    // one is 1 + varint length. Payloads of 128+ bytes are LZ4-compressed when
    // that actually shrinks them. Decompression is bounded by a declared size
    // checked against a hard cap, and the bytes it produces are counted
    // (decodedBytes) so a caller can rate-limit a peer by what it makes us
    // expand, not just by what it sends.
    class Connection {
    public:
        static constexpr std::size_t kMaxPacketBytes = 1180;   // body; the session adds 19 bytes of header+tag
        static constexpr std::size_t kMaxFragmentBytes = 900;
        // A peer that has not acknowledged this much is considered gone.
        static constexpr std::size_t kMaxPendingBytes = 8u << 20;
        static constexpr std::size_t kMaxMessageBytes = 4u << 20;
        static constexpr std::size_t kMaxUnreliableBytes = 16u << 10;
        static constexpr std::size_t kCompressMinBytes = 128;
        // Reliable sequence numbers travel as 16 bits, so the backlog must stay far below 2^15.
        static constexpr std::size_t kMaxPendingMessages = 12000;

        // Queues a message for reliable, ordered delivery. False when the
        // backlog is full (the link is dead or hopelessly slow).
        bool sendReliable(std::span<const std::uint8_t> payload);
        void sendUnreliable(std::span<const std::uint8_t> payload);

        // The next packet body due at `now` (seconds, monotonic): resends,
        // fresh messages and the ack. Empty when there is nothing to say.
        // `forceKeepAlive` emits one even then.
        [[nodiscard]] std::optional<std::vector<std::uint8_t>> buildPacket(double now, bool forceKeepAlive = false);
        // Feeds a received packet body. False if it is malformed.
        bool receivePacket(double now, std::span<const std::uint8_t> body);

        struct Message { bool reliable{}; std::vector<std::uint8_t> data; };
        [[nodiscard]] std::optional<Message> takeMessage();

        [[nodiscard]] double roundTripSeconds() const noexcept { return rtt_; }
        [[nodiscard]] double lastReceiveTime() const noexcept { return lastReceive_; }
        [[nodiscard]] std::size_t pendingBytes() const noexcept { return pendingBytes_; }
        [[nodiscard]] bool overflowed() const noexcept { return overflowed_; }
        [[nodiscard]] std::uint64_t bytesSent() const noexcept { return bytesSent_; }
        [[nodiscard]] std::uint64_t bytesReceived() const noexcept { return bytesReceived_; }
        // Bytes produced by decoding (decompressed size), for flood accounting.
        [[nodiscard]] std::uint64_t decodedBytes() const noexcept { return decodedBytes_; }
        void touch(const double now) noexcept { lastReceive_ = now; }

    private:
        struct Pending {
            std::uint32_t seq{};
            bool more{};
            bool compressed{};
            std::vector<std::uint8_t> data;
            double firstSent{-1.0};
            double lastSent{-1.0};
            int sends{0};
        };
        struct Incoming { bool more{}; bool compressed{}; std::vector<std::uint8_t> data; };

        std::deque<Pending> pending_;
        std::size_t pendingBytes_{0};
        std::uint32_t nextSendSeq_{0};
        std::vector<std::vector<std::uint8_t>> unreliableOut_;

        std::uint32_t expectedSeq_{0};
        std::map<std::uint32_t, Incoming> early_;
        std::vector<std::uint8_t> assembling_;
        bool assemblingCompressed_{false};
        bool assemblingStarted_{false};
        std::deque<Message> inbox_;
        bool ackDirty_{false};

        double rtt_{0.1};
        double lastReceive_{0.0};
        double lastSend_{-1.0};
        bool overflowed_{false};
        std::uint64_t bytesSent_{0};
        std::uint64_t bytesReceived_{0};
        std::uint64_t decodedBytes_{0};
    };
}

#endif // YORK_ENGINE_NET_CONNECTION_HXX
