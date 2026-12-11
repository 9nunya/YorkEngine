#include "engine/image/png_writer.hxx"

#include <algorithm>
#include <array>
#include <cstddef>
#include <fstream>
#include <stdexcept>
#include <string>

namespace york::engine::image {
    std::vector<std::uint8_t> encodePng(const std::uint32_t width, const std::uint32_t height,
                                        const std::vector<std::uint8_t> &rgba) {
        const std::size_t expected = static_cast<std::size_t>(width) * height * 4;
        if (rgba.size() != expected)
            throw std::runtime_error("encodePng: pixel buffer is " + std::to_string(rgba.size()) +
                                     " bytes, expected " + std::to_string(expected));

        std::array<std::uint32_t, 256> crcTable{};
        for (std::uint32_t n = 0; n < 256; ++n) {
            std::uint32_t c = n;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? 0xedb88320u ^ (c >> 1) : c >> 1;
            crcTable[n] = c;
        }

        std::vector<std::uint8_t> out{0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
        const auto be32 = [](std::vector<std::uint8_t> &v, const std::uint32_t x) {
            v.push_back(static_cast<std::uint8_t>(x >> 24));
            v.push_back(static_cast<std::uint8_t>(x >> 16));
            v.push_back(static_cast<std::uint8_t>(x >> 8));
            v.push_back(static_cast<std::uint8_t>(x));
        };
        const auto chunk = [&](const char *type, const std::vector<std::uint8_t> &data) {
            be32(out, static_cast<std::uint32_t>(data.size()));
            const std::size_t start = out.size();
            out.insert(out.end(), type, type + 4);
            out.insert(out.end(), data.begin(), data.end());
            std::uint32_t crc = 0xffffffffu;
            for (std::size_t i = start; i < out.size(); ++i) crc = crcTable[(crc ^ out[i]) & 0xffu] ^ (crc >> 8);
            be32(out, crc ^ 0xffffffffu);
        };

        std::vector<std::uint8_t> header;
        be32(header, width);
        be32(header, height);
        header.insert(header.end(), {8, 6, 0, 0, 0}); // 8-bit, RGBA, deflate, no filter method change, no interlace
        chunk("IHDR", header);

        std::vector<std::uint8_t> raw;
        raw.reserve(static_cast<std::size_t>(height) * (static_cast<std::size_t>(width) * 4 + 1));
        for (std::uint32_t y = 0; y < height; ++y) {
            raw.push_back(0); // filter: none
            const auto row = rgba.begin() + static_cast<std::ptrdiff_t>(static_cast<std::size_t>(y) * width * 4);
            raw.insert(raw.end(), row, row + static_cast<std::ptrdiff_t>(static_cast<std::size_t>(width) * 4));
        }

        std::vector<std::uint8_t> z{0x78, 0x01};
        for (std::size_t offset = 0; offset < raw.size(); offset += 65535) {
            const std::size_t length = std::min<std::size_t>(65535, raw.size() - offset);
            z.push_back(offset + length == raw.size() ? 1 : 0);
            z.push_back(static_cast<std::uint8_t>(length));
            z.push_back(static_cast<std::uint8_t>(length >> 8));
            z.push_back(static_cast<std::uint8_t>(~length));
            z.push_back(static_cast<std::uint8_t>(~length >> 8));
            z.insert(z.end(), raw.begin() + static_cast<std::ptrdiff_t>(offset),
                     raw.begin() + static_cast<std::ptrdiff_t>(offset + length));
        }
        std::uint32_t a = 1, b = 0;
        for (const std::uint8_t byte : raw) {
            a = (a + byte) % 65521u;
            b = (b + a) % 65521u;
        }
        be32(z, (b << 16) | a);
        chunk("IDAT", z);
        chunk("IEND", {});
        return out;
    }

    void writePng(const std::filesystem::path &file, const std::uint32_t width, const std::uint32_t height,
                  const std::vector<std::uint8_t> &rgba) {
        const auto encoded = encodePng(width, height, rgba);
        std::ofstream stream{file, std::ios::binary};
        if (!stream) throw std::runtime_error("cannot write " + file.string());
        stream.write(reinterpret_cast<const char *>(encoded.data()), static_cast<std::streamsize>(encoded.size()));
        if (!stream) throw std::runtime_error("cannot write " + file.string());
    }
}
