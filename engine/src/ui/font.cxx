#include "engine/ui/font.hxx"

#include <cmath>
#include <stdexcept>
#include <utility>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

namespace york::engine::ui {
    struct FontFace::Impl {
        std::string bytes;
        stbtt_fontinfo info{};
    };

    FontFace::FontFace(std::string bytes) : impl_{std::make_unique<Impl>()} {
        impl_->bytes = std::move(bytes);
        const auto *data = reinterpret_cast<const unsigned char *>(impl_->bytes.data());
        const int offset = stbtt_GetFontOffsetForIndex(data, 0);
        if (offset < 0 || !stbtt_InitFont(&impl_->info, data, offset))
            throw std::runtime_error("the data is not a usable TrueType or OpenType font");
    }

    FontFace::~FontFace() = default;

    FontMetrics FontFace::metrics(const float pixelSize) const {
        int ascent{};
        int descent{};
        int lineGap{};
        stbtt_GetFontVMetrics(&impl_->info, &ascent, &descent, &lineGap);
        const float scale = stbtt_ScaleForMappingEmToPixels(&impl_->info, pixelSize);
        return {static_cast<float>(ascent) * scale, static_cast<float>(-descent) * scale,
                static_cast<float>(lineGap) * scale};
    }

    bool FontFace::hasGlyph(const char32_t codepoint) const {
        return stbtt_FindGlyphIndex(&impl_->info, static_cast<int>(codepoint)) != 0;
    }

    float FontFace::advance(const char32_t codepoint, const float pixelSize) const {
        int advanceWidth{};
        int leftSideBearing{};
        stbtt_GetCodepointHMetrics(&impl_->info, static_cast<int>(codepoint), &advanceWidth, &leftSideBearing);
        return static_cast<float>(advanceWidth) * stbtt_ScaleForMappingEmToPixels(&impl_->info, pixelSize);
    }

    float FontFace::kerning(const char32_t left, const char32_t right, const float pixelSize) const {
        const int units = stbtt_GetCodepointKernAdvance(&impl_->info, static_cast<int>(left), static_cast<int>(right));
        return static_cast<float>(units) * stbtt_ScaleForMappingEmToPixels(&impl_->info, pixelSize);
    }

    GlyphBitmap FontFace::rasterize(const char32_t codepoint, const float pixelSize) const {
        const float scale = stbtt_ScaleForMappingEmToPixels(&impl_->info, pixelSize);
        GlyphBitmap glyph;
        int width{};
        int height{};
        int xOffset{};
        int yOffset{};
        unsigned char *pixels = stbtt_GetCodepointBitmap(&impl_->info, scale, scale, static_cast<int>(codepoint),
                                                         &width, &height, &xOffset, &yOffset);
        if (pixels == nullptr)
            return glyph;
        glyph.width = width;
        glyph.height = height;
        glyph.xOffset = xOffset;
        glyph.yOffset = yOffset;
        glyph.pixels.assign(pixels, pixels + static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
        stbtt_FreeBitmap(pixels, nullptr);
        return glyph;
    }

    FontLibrary::FontLibrary() {
        const auto data = defaultFontData();
        registerFont(std::string{kDefaultFontName},
                     std::string{reinterpret_cast<const char *>(data.data()), data.size()});
    }

    void FontLibrary::registerFont(std::string name, std::string bytes) {
        if (name.empty())
            throw std::invalid_argument("a font needs a name");
        Entry entry{std::make_shared<FontFace>(std::move(bytes)), nextId_++};
        missing_.erase(name);
        faces_.insert_or_assign(std::move(name), std::move(entry));
    }

    void FontLibrary::setAssetProvider(AssetBytes provider) {
        provider_ = std::move(provider);
        missing_.clear();
    }

    const FontLibrary::Entry *FontLibrary::lookup(const std::string_view name) {
        if (const auto found = faces_.find(name); found != faces_.end())
            return &found->second;
        if (!provider_ || missing_.contains(name))
            return nullptr;
        // An unknown name may be a project font asset id; the result is cached
        // either way so a missing font is not looked up every frame.
        if (auto bytes = provider_(name)) {
            try {
                registerFont(std::string{name}, std::move(*bytes));
                return &faces_.find(name)->second;
            } catch (const std::runtime_error &) {
                // Not a font: handled as missing below.
            }
        }
        missing_.emplace(name);
        return nullptr;
    }

    const FontFace &FontLibrary::resolve(const std::string_view name) {
        if (const Entry *entry = lookup(name))
            return *entry->face;
        return *faces_.find(kDefaultFontName)->second.face;
    }

    std::uint32_t FontLibrary::faceId(const FontFace &face) const {
        for (const auto &[name, entry] : faces_)
            if (entry.face.get() == &face)
                return entry.id;
        return 0;
    }

    bool FontLibrary::isKnown(const std::string_view name) {
        return lookup(name) != nullptr;
    }
}
