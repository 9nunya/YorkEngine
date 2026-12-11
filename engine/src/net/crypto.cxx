#include "engine/net/crypto.hxx"

#include <cstdlib>
#include <cstring>

extern "C" {
#include "monocypher.h"
}

#if defined(__APPLE__)
#include <stdlib.h>
#elif defined(_WIN32)
#include <windows.h>
#include <bcrypt.h>
#else
#include <sys/random.h>
#endif

namespace york::engine::net::crypto {
    void randomBytes(const std::span<std::uint8_t> out) {
#if defined(__APPLE__)
        arc4random_buf(out.data(), out.size());
#elif defined(_WIN32)
        if (BCryptGenRandom(nullptr, out.data(), static_cast<ULONG>(out.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
            std::abort();   // no entropy: refuse to continue with guessable keys
#else
        std::size_t done = 0;
        while (done < out.size()) {
            const auto got = getrandom(out.data() + done, out.size() - done, 0);
            if (got < 0) std::abort();
            done += static_cast<std::size_t>(got);
        }
#endif
    }

    void wipe(Key &key) noexcept { crypto_wipe(key.data(), key.size()); }

    KeyPair generateKeyPair() {
        KeyPair pair;
        randomBytes(pair.secret);
        crypto_x25519_public_key(pair.pub.data(), pair.secret.data());
        return pair;
    }

    KeyPair keyPairFromSecret(const Key &secret) {
        KeyPair pair;
        pair.secret = secret;
        crypto_x25519_public_key(pair.pub.data(), pair.secret.data());
        return pair;
    }

    std::string toHex(const Key &key) {
        static constexpr char digits[] = "0123456789abcdef";
        std::string out;
        for (const std::uint8_t b : key) { out.push_back(digits[b >> 4]); out.push_back(digits[b & 15]); }
        return out;
    }

    std::optional<Key> keyFromHex(const std::string_view text) {
        if (text.size() != 64) return std::nullopt;
        Key key{};
        for (std::size_t i = 0; i < 32; ++i) {
            const auto nibble = [](const char c) -> int { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
            const int hi = nibble(text[2 * i]), lo = nibble(text[2 * i + 1]);
            if (hi < 0 || lo < 0) return std::nullopt;
            key[i] = static_cast<std::uint8_t>(hi * 16 + lo);
        }
        return key;
    }

    std::optional<SessionKeys> deriveSessionKeys(const Key &mySecret, const Key &clientPub, const Key &serverPub,
                                                 const bool iAmClient) {
        Key shared{};
        crypto_x25519(shared.data(), mySecret.data(), iAmClient ? serverPub.data() : clientPub.data());
        static constexpr Key zero{};
        if (crypto_verify32(shared.data(), zero.data()) == 0)
            return std::nullopt;
        std::uint8_t input[96];
        std::memcpy(input, shared.data(), 32);
        std::memcpy(input + 32, clientPub.data(), 32);
        std::memcpy(input + 64, serverPub.data(), 32);
        std::uint8_t out[64];
        crypto_blake2b(out, sizeof out, input, sizeof input);
        SessionKeys keys;
        std::memcpy(keys.clientToServer.data(), out, 32);
        std::memcpy(keys.serverToClient.data(), out + 32, 32);
        crypto_wipe(shared.data(), shared.size());
        crypto_wipe(input, sizeof input);
        crypto_wipe(out, sizeof out);
        return keys;
    }

    namespace {
        void makeNonce(std::uint8_t nonce[24], const std::uint8_t kind, const bool clientToServer,
                       const std::uint64_t counter) {
            std::memset(nonce, 0, 24);
            nonce[0] = clientToServer ? 1 : 2;
            nonce[1] = kind;
            std::memcpy(nonce + 2, &counter, sizeof counter);
        }
    }

    std::vector<std::uint8_t> seal(const Key &key, const std::uint8_t kind, const bool clientToServer,
                                   const std::uint64_t counter, const std::span<const std::uint8_t> associated,
                                   const std::span<const std::uint8_t> plain) {
        std::uint8_t nonce[24];
        makeNonce(nonce, kind, clientToServer, counter);
        std::vector<std::uint8_t> out(plain.size() + kTagBytes);
        crypto_aead_lock(out.data() + kTagBytes, out.data(), key.data(), nonce, associated.data(),
                         associated.size(), plain.data(), plain.size());
        return out;   // tag first, then ciphertext
    }

    std::optional<std::vector<std::uint8_t>> open(const Key &key, const std::uint8_t kind, const bool clientToServer,
                                                  const std::uint64_t counter,
                                                  const std::span<const std::uint8_t> associated,
                                                  const std::span<const std::uint8_t> sealed) {
        if (sealed.size() < kTagBytes)
            return std::nullopt;
        std::uint8_t nonce[24];
        makeNonce(nonce, kind, clientToServer, counter);
        std::vector<std::uint8_t> plain(sealed.size() - kTagBytes);
        if (crypto_aead_unlock(plain.data(), sealed.data(), key.data(), nonce, associated.data(), associated.size(),
                               sealed.data() + kTagBytes, plain.size()) != 0)
            return std::nullopt;
        return plain;
    }

    std::array<std::uint8_t, 16> mac16(const Key &key, const std::span<const std::uint8_t> data) {
        std::array<std::uint8_t, 16> out{};
        crypto_blake2b_keyed(out.data(), out.size(), key.data(), key.size(), data.data(), data.size());
        return out;
    }

    bool equal16(const std::span<const std::uint8_t> a, const std::span<const std::uint8_t> b) {
        return a.size() == 16 && b.size() == 16 && crypto_verify16(a.data(), b.data()) == 0;
    }

    std::uint64_t ReplayWindow::reconstruct(const std::uint16_t low) const noexcept {
        const std::uint64_t expected = highest_ + 1;
        std::uint64_t candidate = (expected & ~std::uint64_t{0xFFFF}) | low;
        if (candidate + 0x8000 < expected)
            candidate += 0x10000;
        else if (candidate > expected + 0x8000 && candidate >= 0x10000)
            candidate -= 0x10000;
        return candidate;
    }

    bool ReplayWindow::fresh(const std::uint64_t counter) const noexcept {
        if (counter == 0)
            return false;
        if (counter > highest_)
            return true;
        const std::uint64_t age = highest_ - counter;
        return age < 64 && (seen_ & (std::uint64_t{1} << age)) == 0;
    }

    void ReplayWindow::accept(const std::uint64_t counter) noexcept {
        if (counter > highest_) {
            const std::uint64_t shift = counter - highest_;
            seen_ = shift >= 64 ? 0 : seen_ << shift;
            seen_ |= 1;
            highest_ = counter;
        } else {
            seen_ |= std::uint64_t{1} << (highest_ - counter);
        }
    }
}
