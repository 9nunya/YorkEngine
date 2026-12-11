#ifndef YORK_ENGINE_NET_BYTE_STREAM_HXX
#define YORK_ENGINE_NET_BYTE_STREAM_HXX

#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

namespace york::engine::net {
    // Little-endian, append-only writer.
    class ByteWriter {
    public:
        void u8(const std::uint8_t v) { bytes_.push_back(v); }
        void u16(const std::uint16_t v) { put(v); }
        void u32(const std::uint32_t v) { put(v); }
        void u64(const std::uint64_t v) { put(v); }
        void f32(const float v) { put(v); }
        void f64(const double v) { put(v); }
        void boolean(const bool v) { u8(v ? 1 : 0); }
        // LEB128: small numbers (ids, counts, lengths) take one byte.
        void varint(std::uint64_t v) {
            while (v >= 0x80) { u8(static_cast<std::uint8_t>(v | 0x80)); v >>= 7; }
            u8(static_cast<std::uint8_t>(v));
        }
        void string(const std::string_view s) {
            varint(s.size());
            bytes_.insert(bytes_.end(), s.begin(), s.end());
        }
        void raw(const std::span<const std::uint8_t> data) { bytes_.insert(bytes_.end(), data.begin(), data.end()); }
        void vec2(const glm::vec2 v) { f32(v.x); f32(v.y); }
        void vec3(const glm::vec3 v) { f32(v.x); f32(v.y); f32(v.z); }
        void vec4(const glm::vec4 v) { f32(v.x); f32(v.y); f32(v.z); f32(v.w); }
        void quat(const glm::quat q) { f32(q.w); f32(q.x); f32(q.y); f32(q.z); }

        [[nodiscard]] const std::vector<std::uint8_t> &bytes() const noexcept { return bytes_; }
        [[nodiscard]] std::vector<std::uint8_t> take() noexcept { return std::move(bytes_); }
        [[nodiscard]] std::size_t size() const noexcept { return bytes_.size(); }

    private:
        template<class T> void put(const T v) {
            std::uint8_t raw[sizeof(T)];
            std::memcpy(raw, &v, sizeof(T));   // the engine targets little-endian hosts only
            bytes_.insert(bytes_.end(), raw, raw + sizeof(T));
        }
        std::vector<std::uint8_t> bytes_;
    };

    // Bounds-checked reader. After any read past the end `ok()` is false and
    // every further read returns zero values, so a malformed packet from the
    // network can never read out of range; callers check ok() once at the end.
    class ByteReader {
    public:
        explicit ByteReader(const std::span<const std::uint8_t> data) : data_{data} {}

        [[nodiscard]] std::uint8_t u8() { return get<std::uint8_t>(); }
        [[nodiscard]] std::uint16_t u16() { return get<std::uint16_t>(); }
        [[nodiscard]] std::uint32_t u32() { return get<std::uint32_t>(); }
        [[nodiscard]] std::uint64_t u64() { return get<std::uint64_t>(); }
        [[nodiscard]] float f32() { return get<float>(); }
        [[nodiscard]] double f64() { return get<double>(); }
        [[nodiscard]] bool boolean() { return u8() != 0; }
        [[nodiscard]] std::uint64_t varint() {
            std::uint64_t result = 0;
            for (unsigned shift = 0; shift < 64; shift += 7) {
                const std::uint8_t byte = u8();
                result |= static_cast<std::uint64_t>(byte & 0x7F) << shift;
                if ((byte & 0x80) == 0 || !ok_) return result;
            }
            ok_ = false;
            return 0;
        }
        // `maxLength` bounds what a peer can make us allocate.
        [[nodiscard]] std::string string(const std::size_t maxLength = 1u << 16) {
            const std::uint64_t length = varint();
            if (!ok_ || length > maxLength || length > data_.size() - pos_) { ok_ = false; return {}; }
            std::string result{reinterpret_cast<const char *>(data_.data() + pos_), static_cast<std::size_t>(length)};
            pos_ += static_cast<std::size_t>(length);
            return result;
        }
        [[nodiscard]] std::span<const std::uint8_t> raw(const std::size_t count) {
            if (!ok_ || count > data_.size() - pos_) { ok_ = false; return {}; }
            auto view = data_.subspan(pos_, count);
            pos_ += count;
            return view;
        }
        [[nodiscard]] glm::vec2 vec2() { const float x = f32(); const float y = f32(); return {x, y}; }
        [[nodiscard]] glm::vec3 vec3() { const float x = f32(); const float y = f32(); const float z = f32(); return {x, y, z}; }
        [[nodiscard]] glm::vec4 vec4() {
            const float x = f32(); const float y = f32(); const float z = f32(); const float w = f32();
            return {x, y, z, w};
        }
        [[nodiscard]] glm::quat quat() {
            const float w = f32(); const float x = f32(); const float y = f32(); const float z = f32();
            return {w, x, y, z};
        }

        [[nodiscard]] bool ok() const noexcept { return ok_; }
        [[nodiscard]] bool atEnd() const noexcept { return pos_ >= data_.size(); }
        [[nodiscard]] std::size_t remaining() const noexcept { return data_.size() - pos_; }

    private:
        template<class T> T get() {
            T value{};
            if (!ok_ || sizeof(T) > data_.size() - pos_) { ok_ = false; return value; }
            std::memcpy(&value, data_.data() + pos_, sizeof(T));
            pos_ += sizeof(T);
            return value;
        }
        std::span<const std::uint8_t> data_;
        std::size_t pos_{0};
        bool ok_{true};
    };
}

#endif // YORK_ENGINE_NET_BYTE_STREAM_HXX
