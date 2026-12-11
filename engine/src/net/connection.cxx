#include "engine/net/connection.hxx"

#include <algorithm>

#include "lz4.h"

namespace york::engine::net {
    namespace {
        // Kind byte: low two bits the channel, then flags.
        enum : std::uint8_t { kUnreliable = 1, kReliable = 2, kTypeMask = 3, kMore = 4, kCompressed = 8, kKnownBits = 15 };
        constexpr std::uint32_t kReorderWindow = 4096;
        constexpr double kKeepAliveSeconds = 0.5;

        // payload -> varint(original size) + LZ4 block, or empty when it would not shrink.
        std::vector<std::uint8_t> compress(const std::span<const std::uint8_t> payload) {
            if (payload.size() < Connection::kCompressMinBytes || payload.size() > Connection::kMaxMessageBytes ||
                payload.size() > static_cast<std::size_t>(LZ4_MAX_INPUT_SIZE))
                return {};
            ByteWriter header;
            header.varint(payload.size());
            const std::size_t headerSize = header.size();
            std::vector<std::uint8_t> out = header.take();
            out.resize(headerSize + static_cast<std::size_t>(LZ4_compressBound(static_cast<int>(payload.size()))));
            const int written = LZ4_compress_default(reinterpret_cast<const char *>(payload.data()),
                                                     reinterpret_cast<char *>(out.data() + headerSize),
                                                     static_cast<int>(payload.size()),
                                                     static_cast<int>(out.size() - headerSize));
            if (written <= 0 || headerSize + static_cast<std::size_t>(written) + 8 >= payload.size())
                return {};   // incompressible: sending it raw is cheaper
            out.resize(headerSize + static_cast<std::size_t>(written));
            return out;
        }

        // Inverse of compress(). The declared size is capped before anything is allocated,
        // and the block must decode to exactly that size.
        bool decompress(const std::span<const std::uint8_t> packed, const std::size_t cap,
                        std::vector<std::uint8_t> &out) {
            ByteReader in{packed};
            const std::uint64_t declared = in.varint();
            if (!in.ok() || declared == 0 || declared > cap)
                return false;
            const auto block = in.raw(in.remaining());
            out.resize(static_cast<std::size_t>(declared));
            const int got = LZ4_decompress_safe(reinterpret_cast<const char *>(block.data()),
                                                reinterpret_cast<char *>(out.data()), static_cast<int>(block.size()),
                                                static_cast<int>(out.size()));
            return got == static_cast<int>(declared);
        }

        // 16-bit serial-number helpers: reliable sequence numbers wrap on the wire.
        std::uint32_t expandNear(const std::uint32_t reference, const std::uint16_t value) {
            return reference + static_cast<std::uint32_t>(static_cast<std::int32_t>(
                       static_cast<std::int16_t>(static_cast<std::uint16_t>(value - static_cast<std::uint16_t>(reference)))));
        }
    }

    bool Connection::sendReliable(const std::span<const std::uint8_t> payload) {
        const auto packed = compress(payload);
        const std::span<const std::uint8_t> body = packed.empty() ? payload : std::span<const std::uint8_t>{packed};
        const std::size_t fragments = std::max<std::size_t>(1, (body.size() + kMaxFragmentBytes - 1) / kMaxFragmentBytes);
        if (payload.size() > kMaxMessageBytes || pendingBytes_ + body.size() > kMaxPendingBytes ||
            pending_.size() + fragments > kMaxPendingMessages) {
            overflowed_ = true;
            return false;
        }
        std::size_t offset = 0;
        do {
            const std::size_t take = std::min(kMaxFragmentBytes, body.size() - offset);
            Pending message;
            message.seq = nextSendSeq_++;
            message.more = offset + take < body.size();
            message.compressed = !packed.empty();
            message.data.assign(body.begin() + static_cast<std::ptrdiff_t>(offset),
                                body.begin() + static_cast<std::ptrdiff_t>(offset + take));
            pendingBytes_ += message.data.size();
            pending_.push_back(std::move(message));
            offset += take;
        } while (offset < body.size());
        return true;
    }

    void Connection::sendUnreliable(const std::span<const std::uint8_t> payload) {
        if (unreliableOut_.size() > 512)
            return;
        auto packed = compress(payload);
        // Internally the first byte says whether the rest is compressed; on the wire that is the kind flag.
        std::vector<std::uint8_t> tagged;
        tagged.reserve((packed.empty() ? payload.size() : packed.size()) + 1);
        tagged.push_back(packed.empty() ? 0 : 1);
        if (packed.empty())
            tagged.insert(tagged.end(), payload.begin(), payload.end());
        else
            tagged.insert(tagged.end(), packed.begin(), packed.end());
        if (tagged.size() - 1 > kMaxFragmentBytes)
            return;
        unreliableOut_.push_back(std::move(tagged));
    }

    std::optional<std::vector<std::uint8_t>> Connection::buildPacket(const double now, const bool forceKeepAlive) {
        ByteWriter out;
        out.u16(static_cast<std::uint16_t>(expectedSeq_));   // cumulative ack, wraps
        const double rto = std::clamp(rtt_ * 1.5 + 0.02, 0.05, 0.5);
        bool any = false;
        for (Pending &message : pending_) {
            if (message.sends > 0 && now - message.lastSent < rto)
                continue;
            if (out.size() + 1 + 2 + 2 + message.data.size() > kMaxPacketBytes)
                break;
            std::uint8_t kind = kReliable;
            if (message.more) kind |= kMore;
            if (message.compressed) kind |= kCompressed;
            out.u8(kind);
            out.u16(static_cast<std::uint16_t>(message.seq));
            out.varint(message.data.size());
            out.raw(message.data);
            if (message.sends == 0)
                message.firstSent = now;
            message.lastSent = now;
            ++message.sends;
            any = true;
        }
        for (const auto &tagged : unreliableOut_) {
            if (out.size() + 1 + 2 + tagged.size() > kMaxPacketBytes)
                break;
            out.u8(tagged[0] != 0 ? (kUnreliable | kCompressed) : kUnreliable);
            out.varint(tagged.size() - 1);
            out.raw(std::span<const std::uint8_t>{tagged}.subspan(1));
            any = true;
        }
        // Whatever did not fit is stale by the next flush: state is resent.
        unreliableOut_.clear();
        if (!any && !ackDirty_ && !(forceKeepAlive && now - lastSend_ >= kKeepAliveSeconds))
            return std::nullopt;
        ackDirty_ = false;
        lastSend_ = now;
        auto bytes = out.take();
        bytesSent_ += bytes.size();
        return bytes;
    }

    bool Connection::receivePacket(const double now, const std::span<const std::uint8_t> body) {
        ByteReader in{body};
        const std::uint16_t ackLow = in.u16();
        if (!in.ok())
            return false;
        // The ack can only cover what we sent: anything beyond nextSendSeq_ is a lie.
        const std::uint32_t ack = expandNear(nextSendSeq_, ackLow);
        if (static_cast<std::int32_t>(ack - nextSendSeq_) > 0)
            return false;
        bytesReceived_ += body.size();
        lastReceive_ = now;
        // Everything below `ack` has arrived: drop it, and time the trip of
        // anything that was only ever sent once (a resend's ack is ambiguous).
        while (!pending_.empty() && static_cast<std::int32_t>(pending_.front().seq - ack) < 0) {
            const Pending &done = pending_.front();
            if (done.sends == 1 && done.firstSent >= 0.0)
                rtt_ = rtt_ * 0.875 + std::max(now - done.firstSent, 0.0) * 0.125;
            pendingBytes_ -= done.data.size();
            pending_.pop_front();
        }
        std::size_t packetMessages = 0;
        while (!in.atEnd()) {
            if (++packetMessages > 256)
                return false;
            const std::uint8_t kind = in.u8();
            if ((kind & ~kKnownBits) != 0)
                return false;
            const std::uint8_t type = kind & kTypeMask;
            if (type == kUnreliable) {
                const std::uint64_t length = in.varint();
                if (!in.ok() || length > kMaxPacketBytes)
                    return false;
                const auto data = in.raw(static_cast<std::size_t>(length));
                if (!in.ok()) return false;
                if ((kind & kCompressed) == 0) {
                    inbox_.push_back({false, std::vector<std::uint8_t>(data.begin(), data.end())});
                    decodedBytes_ += data.size();
                } else {
                    std::vector<std::uint8_t> plain;
                    if (!decompress(data, kMaxUnreliableBytes, plain))
                        return false;
                    decodedBytes_ += plain.size();
                    inbox_.push_back({false, std::move(plain)});
                }
            } else if (type == kReliable) {
                const std::uint16_t seqLow = in.u16();
                const std::uint64_t length = in.varint();
                if (!in.ok() || length > kMaxPacketBytes)
                    return false;
                const auto data = in.raw(static_cast<std::size_t>(length));
                if (!in.ok()) return false;
                ackDirty_ = true;   // even a duplicate: the ack may have been lost
                const std::uint32_t seq = expandNear(expectedSeq_, seqLow);
                const std::int32_t ahead = static_cast<std::int32_t>(seq - expectedSeq_);
                if (ahead < 0 || ahead > static_cast<std::int32_t>(kReorderWindow))
                    continue;
                if (early_.size() >= kReorderWindow)
                    continue;
                early_.try_emplace(seq, Incoming{(kind & kMore) != 0, (kind & kCompressed) != 0,
                                                 std::vector<std::uint8_t>(data.begin(), data.end())});
            } else {
                return false;
            }
        }
        // Deliver the contiguous run, joining fragments.
        for (auto it = early_.find(expectedSeq_); it != early_.end(); it = early_.find(expectedSeq_)) {
            // A message's fragments must agree on compression.
            if (!assemblingStarted_) {
                assemblingStarted_ = true;
                assemblingCompressed_ = it->second.compressed;
            } else if (assemblingCompressed_ != it->second.compressed) {
                return false;
            }
            assembling_.insert(assembling_.end(), it->second.data.begin(), it->second.data.end());
            const bool more = it->second.more;
            early_.erase(it);
            ++expectedSeq_;
            if (assembling_.size() > kMaxMessageBytes) {
                overflowed_ = true;
                assembling_.clear();
                return false;
            }
            if (!more) {
                assemblingStarted_ = false;
                if (assemblingCompressed_) {
                    std::vector<std::uint8_t> plain;
                    const bool ok = decompress(assembling_, kMaxMessageBytes, plain);
                    assembling_.clear();
                    if (!ok)
                        return false;
                    decodedBytes_ += plain.size();
                    inbox_.push_back({true, std::move(plain)});
                } else {
                    decodedBytes_ += assembling_.size();
                    inbox_.push_back({true, std::move(assembling_)});
                    assembling_.clear();
                }
            }
        }
        return true;
    }

    std::optional<Connection::Message> Connection::takeMessage() {
        if (inbox_.empty())
            return std::nullopt;
        Message message = std::move(inbox_.front());
        inbox_.pop_front();
        return message;
    }
}
