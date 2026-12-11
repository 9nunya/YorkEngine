#ifndef YORK_ENGINE_UI_LAYOUT_HXX
#define YORK_ENGINE_UI_LAYOUT_HXX

#include <cstddef>
#include <vector>

#include "engine/ui/font.hxx"
#include "engine/ui/gui_object.hxx"

namespace york::engine::ui {
    // One visible object in paint order with the region its ancestors allow it
    // to draw into.
    struct DrawEntry {
        GuiObject *object{};
        Rect clip;
        // This entry and every entry after it that belongs to its subtree.
        std::size_t subtreeSize{1};
    };

    struct Insets {
        float left{};
        float right{};
        float top{};
        float bottom{};
    };

    // Padding of `owner` (a UIPadding child, else the Padding* style
    // properties) in pixels for an object of `size`.
    [[nodiscard]] Insets paddingInsets(const Instance &owner, glm::vec2 size);

    // Lays out every GuiObject below `screen` against `surface` and fills
    // their GuiLayout. Scale resolves against the parent's content area,
    // offsets are pixels; UIListLayout/UIGridLayout/UIPadding and the size
    // constraints on the way are applied, and AutomaticSize sizes to content.
    // Siblings are returned back to front (ZIndex, then tree order); children
    // follow their parent.
    [[nodiscard]] std::vector<DrawEntry> layoutScreen(ScreenGui &screen, const Rect &surface, FontLibrary &fonts);
}

#endif // YORK_ENGINE_UI_LAYOUT_HXX
