#ifndef YORK_ENGINE_UI_GLYPH_ATLAS_HXX
#define YORK_ENGINE_UI_GLYPH_ATLAS_HXX

#include <cstdint>
#include <unordered_map>
#include <vector>

#include <glm/glm.hpp>

#include "engine/ui/font.hxx"

namespace york::engine::ui {
    struct AtlasGlyph {
        // Index into GlyphAtlas::pages(); meaningless when `size` is zero.
        std::uint32_t page{};
        glm::vec2 uvMin{};
        glm::vec2 uvMax{};
        // From the pen position on the baseline to the bitmap's top-left, and
        // the bitmap's extent, in raster pixels.
        glm::vec2 offset{};
        glm::vec2 size{};
    };

    // CPU side of the glyph cache: 8-bit coverage pages filled on demand, one
    // glyph per (face, codepoint, raster size). The renderer uploads dirty
    // pages; nothing here touches the GPU.
    class GlyphAtlas {
    public:
        static constexpr int kPageSize = 1024;

        struct Page {
            std::vector<std::uint8_t> pixels;
            // Bumped whenever pixels change, so an uploader knows what is stale.
            std::uint64_t version{};
        };

        // Glyphs with no outline (spaces) come back with a zero size.
        [[nodiscard]] const AtlasGlyph &get(const FontFace &face, std::uint32_t faceId, char32_t codepoint,
                                            int rasterSize);

        [[nodiscard]] const std::vector<Page> &pages() const noexcept { return pages_; }

    private:
        struct Key {
            std::uint32_t face;
            char32_t codepoint;
            int size;
            bool operator==(const Key &other) const noexcept {
                return face == other.face && codepoint == other.codepoint && size == other.size;
            }
        };
        struct KeyHash {
            std::size_t operator()(const Key &key) const noexcept {
                return (static_cast<std::size_t>(key.face) * 1000003u) ^
                       (static_cast<std::size_t>(key.codepoint) * 8191u) ^ static_cast<std::size_t>(key.size);
            }
        };

        [[nodiscard]] std::uint32_t reserve(int width, int height, int &x, int &y);

        std::unordered_map<Key, AtlasGlyph, KeyHash> glyphs_;
        std::vector<Page> pages_;
        // Shelf packer state of the newest page.
        int shelfX_{};
        int shelfY_{};
        int shelfHeight_{};
    };
}

#endif // YORK_ENGINE_UI_GLYPH_ATLAS_HXX
