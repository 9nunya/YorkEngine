#ifndef YORK_ENGINE_IMAGE_PNG_WRITER_HXX
#define YORK_ENGINE_IMAGE_PNG_WRITER_HXX

#include <cstdint>
#include <filesystem>
#include <vector>

namespace york::engine::image {
    // Encodes 8-bit RGBA pixels (4 bytes per texel, row-major, top row first)
    // as a PNG file. Uses stored deflate blocks, so there is no compression
    // and no image library dependency: the output is for looking at, not for
    // shipping, and the engine links nothing extra to produce it.
    [[nodiscard]] std::vector<std::uint8_t> encodePng(std::uint32_t width, std::uint32_t height,
                                                      const std::vector<std::uint8_t> &rgba);

    // Encodes and writes to `file`. Throws std::runtime_error if the file
    // cannot be written, or if `rgba` is not width*height*4 bytes.
    void writePng(const std::filesystem::path &file, std::uint32_t width, std::uint32_t height,
                  const std::vector<std::uint8_t> &rgba);
}

#endif
