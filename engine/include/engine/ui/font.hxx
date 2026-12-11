#ifndef YORK_ENGINE_UI_FONT_HXX
#define YORK_ENGINE_UI_FONT_HXX

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace york::engine::ui {
    struct FontMetrics {
        // Distances in pixels at the requested size. Ascent is above the
        // baseline, descent below it (both positive).
        float ascent{};
        float descent{};
        float lineGap{};
        [[nodiscard]] float lineHeight() const noexcept { return ascent + descent + lineGap; }
    };

    // One rasterized glyph: 8-bit coverage, rows tightly packed. The offset is
    // from the pen position on the baseline to the bitmap's top-left (+Y down).
    struct GlyphBitmap {
        int width{};
        int height{};
        int xOffset{};
        int yOffset{};
        std::vector<std::uint8_t> pixels;
    };

    // The TTF/OTF bytes behind one font family. Measuring needs no GPU and no
    // atlas; rasterization is separate and only runs for glyphs that are drawn.
    class FontFace {
    public:
        // Throws std::runtime_error if the bytes are not a usable font.
        explicit FontFace(std::string bytes);
        ~FontFace();
        FontFace(const FontFace &) = delete;
        FontFace &operator=(const FontFace &) = delete;

        [[nodiscard]] FontMetrics metrics(float pixelSize) const;
        [[nodiscard]] bool hasGlyph(char32_t codepoint) const;
        [[nodiscard]] float advance(char32_t codepoint, float pixelSize) const;
        // Extra advance between two neighbouring glyphs (kern table or GPOS).
        [[nodiscard]] float kerning(char32_t left, char32_t right, float pixelSize) const;
        [[nodiscard]] GlyphBitmap rasterize(char32_t codepoint, float pixelSize) const;

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

    // The font that ships inside the engine (IBM Plex Sans Regular, SIL OFL).
    [[nodiscard]] std::span<const unsigned char> defaultFontData();

    inline constexpr std::string_view kDefaultFontName = "Default";

    // Fonts by name. "Default" is always present. A font set on a GuiObject
    // is a registered family name or the id of a project font asset; a name
    // that resolves to nothing falls back to Default.
    class FontLibrary {
    public:
        // Returns the bytes of a project asset, or nullopt for an unknown id.
        using AssetBytes = std::function<std::optional<std::string>(std::string_view assetId)>;

        FontLibrary();

        // Throws std::runtime_error for bytes that are not a font.
        void registerFont(std::string name, std::string bytes);
        void setAssetProvider(AssetBytes provider);
        // Never null: unknown names resolve to the default face.
        [[nodiscard]] const FontFace &resolve(std::string_view name);
        // Stable per face, so caches can key on it.
        [[nodiscard]] std::uint32_t faceId(const FontFace &face) const;
        [[nodiscard]] bool isKnown(std::string_view name);

    private:
        struct Entry {
            std::shared_ptr<FontFace> face;
            std::uint32_t id{};
        };
        [[nodiscard]] const Entry *lookup(std::string_view name);

        std::map<std::string, Entry, std::less<>> faces_;
        std::set<std::string, std::less<>> missing_;
        AssetBytes provider_;
        std::uint32_t nextId_{1};
    };
}

#endif // YORK_ENGINE_UI_FONT_HXX
