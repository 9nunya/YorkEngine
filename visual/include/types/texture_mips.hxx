#ifndef YORK_TEXTURE_MIPS_HXX
#define YORK_TEXTURE_MIPS_HXX

#include <cstdint>
#include <memory>
#include <vector>

#include "types/scene_data.hxx"
#include "types/texture_data.hxx"

namespace york::types {
    // An image's smaller copies, level 1 down to 1x1 (level 0 is the image).
    struct TextureMips {
        std::vector<std::vector<uint8_t>> levels;
    };

    // How the texels are averaged; also the index into ImageData::mips.
    enum class TextureMipKind : uint32_t { Linear, Srgb, Normal };

    [[nodiscard]] constexpr TextureMipKind mipKind(const TextureColorSpace space, const bool normalMap) {
        return normalMap ? TextureMipKind::Normal
                         : space == TextureColorSpace::Srgb ? TextureMipKind::Srgb : TextureMipKind::Linear;
    }

    [[nodiscard]] TextureMips buildTextureMips(const ImageData &image, TextureMipKind kind);

    // Fills ImageData::mips for every way the bundle's materials read each
    // image. Pure CPU work and the slow half of a texture upload: call it on a
    // loading thread. An image it cannot use is left for the upload to report.
    void prepareTextureMips(VisualAssetBundle &bundle);
}

#endif // YORK_TEXTURE_MIPS_HXX
