#ifndef YORK_ENGINE_NET_BIT_STREAM_HXX
#define YORK_ENGINE_NET_BIT_STREAM_HXX

#include <cstdint>
#include <span>
#include <vector>

namespace york::engine::net {
    // Bit-packed writer: values take exactly the bits their declared range needs.
    class BitWriter {
    public:
        void write(std::uint64_t value, const unsigned bits) {
            for (unsigned i = 0; i < bits; ++i) {
                if (used_ == 0) { bytes_.push_back(0); used_ = 8; }
                --used_;
                if ((value >> i) & 1u) bytes_.back() |= static_cast<std::uint8_t>(1u << used_);
            }
        }
        void bytes(const std::span<const std::uint8_t> data) { for (auto b : data) write(b, 8); }
        [[nodiscard]] std::size_t bitCount() const noexcept { return bytes_.size() * 8 - used_; }
        [[nodiscard]] const std::vector<std::uint8_t> &data() const noexcept { return bytes_; }
        [[nodiscard]] std::vector<std::uint8_t> take() noexcept { return std::move(bytes_); }
    private:
        std::vector<std::uint8_t> bytes_;
        unsigned used_{0};   // unwritten bits left in the last byte
    };

    // Bounds-checked: reading past the end flips ok() and yields zeros.
    class BitReader {
    public:
        explicit BitReader(const std::span<const std::uint8_t> data) : data_{data} {}
        [[nodiscard]] std::uint64_t read(const unsigned bits) {
            std::uint64_t value = 0;
            for (unsigned i = 0; i < bits; ++i) {
                if (pos_ >= data_.size() * 8) { ok_ = false; return 0; }
                const std::uint8_t byte = data_[pos_ >> 3];
                value |= static_cast<std::uint64_t>((byte >> (7 - (pos_ & 7))) & 1u) << i;
                ++pos_;
            }
            return value;
        }
        [[nodiscard]] bool ok() const noexcept { return ok_; }
        [[nodiscard]] std::size_t bitsLeft() const noexcept { return data_.size() * 8 - pos_; }
    private:
        std::span<const std::uint8_t> data_;
        std::size_t pos_{0};
        bool ok_{true};
    };

    // Bits needed to store 0..maxValue.
    [[nodiscard]] constexpr unsigned bitsFor(std::uint64_t maxValue) noexcept {
        unsigned bits = 0;
        while (maxValue > 0) { ++bits; maxValue >>= 1; }
        return bits;
    }
}

#endif // YORK_ENGINE_NET_BIT_STREAM_HXX
