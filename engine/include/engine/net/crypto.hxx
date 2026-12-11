#ifndef YORK_ENGINE_NET_CRYPTO_HXX
#define YORK_ENGINE_NET_CRYPTO_HXX

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace york::engine::net::crypto {
    using Key = std::array<std::uint8_t, 32>;

    // Operating-system CSPRNG. Everything secret in the net layer (keys,
    // cookies) comes from here, never from a seeded generator.
    void randomBytes(std::span<std::uint8_t> out);

    // Overwrites secret material in a way the compiler cannot elide.
    void wipe(Key &key) noexcept;

    struct KeyPair { Key secret{}; Key pub{}; };
    [[nodiscard]] KeyPair generateKeyPair();
    // The pair for a stored secret, so a server can keep one identity across restarts.
    [[nodiscard]] KeyPair keyPairFromSecret(const Key &secret);
    [[nodiscard]] std::string toHex(const Key &key);
    [[nodiscard]] std::optional<Key> keyFromHex(std::string_view text);

    // One direction of a session: a key plus a strictly increasing counter.
    // Counter 0 is reserved for the handshake reply; data starts at 1.
    struct SessionKeys { Key clientToServer{}; Key serverToClient{}; };
    // X25519, then BLAKE2b over (shared secret, both public keys). Empty if
    // the peer's key is a low-order point (shared secret all zero).
    [[nodiscard]] std::optional<SessionKeys> deriveSessionKeys(const Key &mySecret, const Key &clientPub,
                                                               const Key &serverPub, bool iAmClient);

    constexpr std::size_t kTagBytes = 16;
    // XChaCha20-Poly1305. `kind` and `direction` go into the nonce so the same
    // counter can never be reused across message kinds or directions.
    [[nodiscard]] std::vector<std::uint8_t> seal(const Key &key, std::uint8_t kind, bool clientToServer,
                                                 std::uint64_t counter, std::span<const std::uint8_t> associated,
                                                 std::span<const std::uint8_t> plain);
    // nullopt unless the tag verifies (forged, corrupted or replayed under another counter).
    [[nodiscard]] std::optional<std::vector<std::uint8_t>> open(const Key &key, std::uint8_t kind,
                                                                bool clientToServer, std::uint64_t counter,
                                                                std::span<const std::uint8_t> associated,
                                                                std::span<const std::uint8_t> sealed);

    // Keyed BLAKE2b, 16 bytes: the stateless handshake cookie.
    [[nodiscard]] std::array<std::uint8_t, 16> mac16(const Key &key, std::span<const std::uint8_t> data);
    [[nodiscard]] bool equal16(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b);

    // Sliding window that rejects a counter seen before or too old.
    class ReplayWindow {
    public:
        // The full 64-bit counter nearest to the next expected one whose low 16 bits are `low`.
        [[nodiscard]] std::uint64_t reconstruct(std::uint16_t low) const noexcept;
        [[nodiscard]] bool fresh(std::uint64_t counter) const noexcept;
        void accept(std::uint64_t counter) noexcept;
    private:
        std::uint64_t highest_{0};
        std::uint64_t seen_{0};   // bit i = (highest - i) was accepted
    };
}

#endif // YORK_ENGINE_NET_CRYPTO_HXX
