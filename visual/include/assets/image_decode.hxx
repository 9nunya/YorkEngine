#ifndef YORK_IMAGE_DECODE_HXX
#define YORK_IMAGE_DECODE_HXX

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "types/texture_data.hxx"

namespace york::assets {
    // Decodes encoded image bytes (PNG/JPEG/BMP/TGA/GIF/PSD/HDR/PNM...) into
    // owned RGBA8 pixels. The MIME type is informational only; the decoder
    // sniffs the actual encoding from the bytes so any correct container
    // round-trips. One stb_image implementation lives here so importers can
    // share it without duplicating symbols.
    [[nodiscard]] types::ImageData decodeImage(
        std::string name,
        std::string mimeType,
        const std::vector<uint8_t> &encodedBytes);

    enum class ImageStorage {
        Pixels,    // decoded, ready to upload
        Encoded,   // the image files as they are, for packing
    };

    // Decodes every image that still is `encoded`, a few threads sharing them.
    // With Encoded each is decoded to be sure it can be, and stays as it was.
    // Throws if any cannot be decoded. `progress` gets 0..1, from any thread.
    void decodeImages(std::vector<types::ImageData> &images, ImageStorage storage = ImageStorage::Pixels,
                      const std::function<void(float)> &progress = {});
}

#endif // YORK_IMAGE_DECODE_HXX
