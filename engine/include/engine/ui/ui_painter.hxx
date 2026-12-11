#ifndef YORK_ENGINE_UI_PAINTER_HXX
#define YORK_ENGINE_UI_PAINTER_HXX

#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <vector>

#include "engine/ui/glyph_atlas.hxx"
#include "engine/ui/layout.hxx"
#include "types/ui_draw.hxx"

namespace york::engine::ui {
    // Glyph atlas page N is texture kAtlasTextureBase + N; image textures count
    // up from 1 and the built-in white texture is 0.
    inline constexpr std::uint32_t kAtlasTextureBase = 0x80000000u;

    struct ImageInfo {
        std::uint32_t texture{};
        int width{};
        int height{};
    };

    // Where the scroll bars of a ScrollingFrame are, in surface pixels. The
    // painter draws them and the pointer handling drags them.
    struct ScrollBarGeometry {
        std::optional<Rect> verticalTrack;
        std::optional<Rect> verticalThumb;
        std::optional<Rect> horizontalTrack;
        std::optional<Rect> horizontalThumb;
    };

    [[nodiscard]] ScrollBarGeometry scrollBars(const GuiObject &frame);
    // Product of Opacity over the object and its GuiObject ancestors.
    [[nodiscard]] float groupOpacity(const GuiObject &object);

    struct PaintContext {
        FontLibrary &fonts;
        GlyphAtlas &atlas;
        // The decoded image behind an asset id, or nullopt if it cannot be loaded.
        std::function<std::optional<ImageInfo>(std::string_view assetId)> image;
        // Seconds, for the caret blink.
        double time{};
    };

    // Turns laid-out objects into quads. Pure CPU work: the output goes to the
    // renderer as plain data.
    void paintObjects(const std::vector<DrawEntry> &entries, const PaintContext &context, types::UiDrawData &out);
}

#endif // YORK_ENGINE_UI_PAINTER_HXX
