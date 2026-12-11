#include "engine/ui/glyph_atlas.hxx"

#include <algorithm>
#include <cstring>

namespace york::engine::ui {
    namespace {
        // One empty texel around every glyph keeps bilinear sampling from
        // pulling in a neighbour's edge.
        constexpr int kPadding = 1;
    }

    std::uint32_t GlyphAtlas::reserve(const int width, const int height, int &x, int &y) {
        const int paddedWidth = width + kPadding;
        const int paddedHeight = height + kPadding;
        const auto addPage = [this] {
            Page page;
            page.pixels.assign(static_cast<std::size_t>(kPageSize) * kPageSize, 0);
            pages_.push_back(std::move(page));
            shelfX_ = 0;
            shelfY_ = 0;
            shelfHeight_ = 0;
        };
        if (pages_.empty())
            addPage();
        if (shelfX_ + paddedWidth > kPageSize) {
            shelfY_ += shelfHeight_;
            shelfX_ = 0;
            shelfHeight_ = 0;
        }
        if (shelfY_ + paddedHeight > kPageSize)
            addPage();
        x = shelfX_;
        y = shelfY_;
        shelfX_ += paddedWidth;
        shelfHeight_ = std::max(shelfHeight_, paddedHeight);
        return static_cast<std::uint32_t>(pages_.size() - 1);
    }

    const AtlasGlyph &GlyphAtlas::get(const FontFace &face, const std::uint32_t faceId, const char32_t codepoint,
                                      const int rasterSize) {
        const Key key{faceId, codepoint, rasterSize};
        if (const auto found = glyphs_.find(key); found != glyphs_.end())
            return found->second;

        AtlasGlyph glyph;
        const GlyphBitmap bitmap = face.rasterize(codepoint, static_cast<float>(rasterSize));
        if (bitmap.width > 0 && bitmap.height > 0 && bitmap.width < kPageSize && bitmap.height < kPageSize) {
            int x = 0;
            int y = 0;
            glyph.page = reserve(bitmap.width, bitmap.height, x, y);
            Page &page = pages_[glyph.page];
            for (int row = 0; row < bitmap.height; ++row)
                std::memcpy(&page.pixels[static_cast<std::size_t>(y + row) * kPageSize + static_cast<std::size_t>(x)],
                            &bitmap.pixels[static_cast<std::size_t>(row) * static_cast<std::size_t>(bitmap.width)],
                            static_cast<std::size_t>(bitmap.width));
            ++page.version;
            constexpr float inverse = 1.0f / static_cast<float>(kPageSize);
            glyph.uvMin = {static_cast<float>(x) * inverse, static_cast<float>(y) * inverse};
            glyph.uvMax = {static_cast<float>(x + bitmap.width) * inverse,
                           static_cast<float>(y + bitmap.height) * inverse};
            glyph.offset = {static_cast<float>(bitmap.xOffset), static_cast<float>(bitmap.yOffset)};
            glyph.size = {static_cast<float>(bitmap.width), static_cast<float>(bitmap.height)};
        }
        return glyphs_.emplace(key, glyph).first->second;
    }
}
