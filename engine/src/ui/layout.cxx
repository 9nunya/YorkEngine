#include "engine/ui/layout.hxx"

#include <algorithm>
#include <cmath>

namespace york::engine::ui {
    namespace {
        template <typename T>
        [[nodiscard]] T *firstChildOf(const Instance &parent) {
            for (Instance *child : parent.children())
                if (auto *typed = dynamic_cast<T *>(child))
                    return typed;
            return nullptr;
        }

        [[nodiscard]] std::vector<GuiObject *> visibleChildren(const Instance &parent) {
            std::vector<GuiObject *> result;
            for (Instance *child : parent.children())
                if (auto *object = dynamic_cast<GuiObject *>(child); object != nullptr && object->visible())
                    result.push_back(object);
            return result;
        }

        [[nodiscard]] glm::vec2 clampSize(const GuiObject &object, glm::vec2 size) {
            if (const auto *constraint = firstChildOf<UISizeConstraint>(object)) {
                size = glm::max(size, constraint->minSize);
                if (constraint->maxSize.x > 0.0f) size.x = std::min(size.x, constraint->maxSize.x);
                if (constraint->maxSize.y > 0.0f) size.y = std::min(size.y, constraint->maxSize.y);
            }
            return glm::max(size, glm::vec2{0.0f});
        }

        // Size from Size, the aspect ratio and the size constraint, before
        // AutomaticSize looks at the content.
        [[nodiscard]] glm::vec2 baseSize(const GuiObject &object, const glm::vec2 parentSize) {
            glm::vec2 size = glm::max(object.size().resolve(parentSize), glm::vec2{0.0f});
            if (const auto *aspect = firstChildOf<UIAspectRatioConstraint>(object);
                aspect != nullptr && aspect->aspectRatio > 0.0f) {
                const float ratio = aspect->aspectRatio;
                if (aspect->aspectType == AspectType::FitWithinMaxSize) {
                    if (size.x / std::max(size.y, 1.0e-4f) > ratio) size.x = size.y * ratio;
                    else size.y = size.x / ratio;
                } else if (aspect->dominantAxis == DominantAxis::Width) {
                    size.y = size.x / ratio;
                } else {
                    size.x = size.y * ratio;
                }
            }
            return clampSize(object, size);
        }

        [[nodiscard]] bool sortsBefore(const GuiObject &a, const GuiObject &b, const SortOrder order) {
            if (order == SortOrder::Name)
                return a.name() < b.name();
            return a.layoutOrder() < b.layoutOrder();
        }

        class LayoutPass {
        public:
            explicit LayoutPass(FontLibrary &fonts) : fonts_{fonts} {}

            [[nodiscard]] std::vector<DrawEntry> run(ScreenGui &screen, const Rect &surface) {
                placeChildren(screen, surface.size());
                finalize(screen, surface.min, surface, glm::vec2{0.0f});
                return std::move(order_);
            }

        private:
            // Places the children of `parent` inside an area of `areaSize` whose
            // origin is the parent's (or its canvas's) top-left; child positions are
            // stored relative to that origin. Returns the extent of the content,
            // which AutomaticSize and AutomaticCanvasSize use.
            glm::vec2 placeChildren(Instance &parent, const glm::vec2 areaSize) {
                std::vector<GuiObject *> kids = visibleChildren(parent);
                const Insets padding = paddingInsets(parent, areaSize);
                const glm::vec2 origin{padding.left, padding.top};
                const glm::vec2 inner = glm::max(
                    areaSize - glm::vec2{padding.left + padding.right, padding.top + padding.bottom}, glm::vec2{0.0f});
                const auto *list = firstChildOf<UIListLayout>(parent);
                const auto *grid = list == nullptr ? firstChildOf<UIGridLayout>(parent) : nullptr;

                if (list != nullptr || grid != nullptr) {
                    const SortOrder order = list != nullptr ? list->sortOrder : grid->sortOrder;
                    std::stable_sort(kids.begin(), kids.end(), [order](const GuiObject *a, const GuiObject *b) {
                        return sortsBefore(*a, *b, order);
                    });
                }

                glm::vec2 cell{};
                if (grid != nullptr)
                    cell = glm::max(grid->cellSize.resolve(inner), glm::vec2{0.0f});
                for (GuiObject *kid : kids)
                    sizeObject(*kid, grid != nullptr ? cell : baseSize(*kid, inner));

                if (list != nullptr) placeList(*list, kids, origin, inner);
                else if (grid != nullptr) placeGrid(*grid, kids, origin, inner, cell);
                else
                    for (GuiObject *kid : kids)
                        kid->layoutState().position = origin + kid->position().resolve(inner) -
                                                      kid->anchorPoint() * kid->layoutState().size;

                glm::vec2 extent{padding.left + padding.right, padding.top + padding.bottom};
                for (const GuiObject *kid : kids) {
                    const GuiLayout &state = kid->layoutState();
                    extent = glm::max(extent, state.position + state.size + glm::vec2{padding.right, padding.bottom});
                }
                return extent;
            }

            // Decides one object's size. AutomaticSize axes start at zero so that
            // scale children do not depend on the size being computed, then take
            // the content extent.
            void sizeObject(GuiObject &object, const glm::vec2 base) {
                const bool autoX = object.automaticSize() == AutomaticSize::X || object.automaticSize() == AutomaticSize::XY;
                const bool autoY = object.automaticSize() == AutomaticSize::Y || object.automaticSize() == AutomaticSize::XY;
                glm::vec2 size = base;
                if (autoX) size.x = 0.0f;
                if (autoY) size.y = 0.0f;
                const glm::vec2 extent = layoutObject(object, size);
                if (autoX) size.x = extent.x;
                if (autoY) size.y = extent.y;
                object.layoutState().size = clampSize(object, size);
            }

            // Lays out one object's own content (text, canvas, children) at `size`
            // and returns the extent that content needs.
            glm::vec2 layoutObject(GuiObject &object, const glm::vec2 size) {
                GuiLayout &state = object.layoutState();
                state.size = size;
                state.placed = true;
                const Insets padding = paddingInsets(object, size);
                glm::vec2 textExtent{0.0f};
                state.text = {};
                if (object.hasText() && !object.text().empty()) {
                    const bool autoX = object.automaticSize() == AutomaticSize::X ||
                                       object.automaticSize() == AutomaticSize::XY;
                    const glm::vec2 available = glm::max(
                        size - glm::vec2{padding.left + padding.right, padding.top + padding.bottom}, glm::vec2{0.0f});
                    const FontFace &face = fonts_.resolve(object.font());
                    float pixelSize = object.textSize();
                    if (object.textScaled())
                        pixelSize = fitTextSize(face, object.text(), available, object.textWrapped());
                    TextLayoutOptions options;
                    options.pixelSize = pixelSize;
                    options.wrapped = object.textWrapped();
                    options.truncate = object.textTruncate();
                    if (!autoX && (options.wrapped || options.truncate == TextTruncate::AtEnd))
                        options.maxWidth = available.x;
                    state.text = layoutText(face, object.text(), options);
                    state.textSize = pixelSize;
                    textExtent = state.text.bounds + glm::vec2{padding.left + padding.right, padding.top + padding.bottom};
                }

                if (object.isScrolling()) {
                    glm::vec2 canvas = glm::max(object.canvasSize().resolve(size), glm::vec2{0.0f});
                    const AutomaticSize mode = object.automaticCanvasSize();
                    const bool autoX = mode == AutomaticSize::X || mode == AutomaticSize::XY;
                    const bool autoY = mode == AutomaticSize::Y || mode == AutomaticSize::XY;
                    if (autoX) canvas.x = 0.0f;
                    if (autoY) canvas.y = 0.0f;
                    const glm::vec2 content = placeChildren(object, canvas);
                    if (autoX) canvas.x = content.x;
                    if (autoY) canvas.y = content.y;
                    state.canvas = canvas;
                    // The scroll range is known now; keep the position inside it.
                    object.setCanvasPosition(object.canvasPosition());
                    return textExtent;
                }
                return glm::max(placeChildren(object, size), textExtent);
            }

            void placeList(const UIListLayout &list, const std::vector<GuiObject *> &kids, const glm::vec2 origin,
                           const glm::vec2 inner) const {
                const bool horizontal = list.fillDirection == FillDirection::Horizontal;
                const float gap = list.padding.resolve(horizontal ? inner.x : inner.y);
                float total = 0.0f;
                for (const GuiObject *kid : kids)
                    total += horizontal ? kid->layoutState().size.x : kid->layoutState().size.y;
                if (!kids.empty())
                    total += gap * static_cast<float>(kids.size() - 1);

                const float room = (horizontal ? inner.x : inner.y) - total;
                float along = 0.0f;
                if (horizontal) {
                    if (list.horizontalAlignment == HorizontalAlignment::Center) along = room * 0.5f;
                    else if (list.horizontalAlignment == HorizontalAlignment::Right) along = room;
                } else {
                    if (list.verticalAlignment == VerticalAlignment::Center) along = room * 0.5f;
                    else if (list.verticalAlignment == VerticalAlignment::Bottom) along = room;
                }
                along = std::max(along, 0.0f);

                for (GuiObject *kid : kids) {
                    GuiLayout &state = kid->layoutState();
                    float across = 0.0f;
                    if (horizontal) {
                        const float slack = inner.y - state.size.y;
                        if (list.verticalAlignment == VerticalAlignment::Center) across = slack * 0.5f;
                        else if (list.verticalAlignment == VerticalAlignment::Bottom) across = slack;
                        state.position = origin + glm::vec2{along, across};
                        along += state.size.x + gap;
                    } else {
                        const float slack = inner.x - state.size.x;
                        if (list.horizontalAlignment == HorizontalAlignment::Center) across = slack * 0.5f;
                        else if (list.horizontalAlignment == HorizontalAlignment::Right) across = slack;
                        state.position = origin + glm::vec2{across, along};
                        along += state.size.y + gap;
                    }
                }
            }

            void placeGrid(const UIGridLayout &grid, const std::vector<GuiObject *> &kids, const glm::vec2 origin,
                           const glm::vec2 inner, const glm::vec2 cell) const {
                if (kids.empty()) return;
                const glm::vec2 gap = grid.cellPadding.resolve(inner);
                const bool horizontal = grid.fillDirection == FillDirection::Horizontal;
                const auto count = static_cast<int>(kids.size());
                // How many cells fit along the fill direction; at least one.
                const float length = horizontal ? inner.x : inner.y;
                const float step = (horizontal ? cell.x + gap.x : cell.y + gap.y);
                const int perLine = std::max(1, step > 0.0f ? static_cast<int>(std::floor((length + (horizontal ? gap.x : gap.y)) / step)) : 1);
                const int used = std::min(perLine, count);
                const int lines = (count + perLine - 1) / perLine;
                const int columns = horizontal ? used : lines;
                const int rows = horizontal ? lines : used;
                const glm::vec2 block{static_cast<float>(columns) * cell.x + static_cast<float>(columns - 1) * gap.x,
                                      static_cast<float>(rows) * cell.y + static_cast<float>(rows - 1) * gap.y};
                glm::vec2 offset{0.0f};
                if (grid.horizontalAlignment == HorizontalAlignment::Center) offset.x = (inner.x - block.x) * 0.5f;
                else if (grid.horizontalAlignment == HorizontalAlignment::Right) offset.x = inner.x - block.x;
                if (grid.verticalAlignment == VerticalAlignment::Center) offset.y = (inner.y - block.y) * 0.5f;
                else if (grid.verticalAlignment == VerticalAlignment::Bottom) offset.y = inner.y - block.y;
                offset = glm::max(offset, glm::vec2{0.0f});

                for (int i = 0; i < count; ++i) {
                    const int line = i / perLine;
                    const int index = i % perLine;
                    const int column = horizontal ? index : line;
                    const int row = horizontal ? line : index;
                    kids[static_cast<std::size_t>(i)]->layoutState().position =
                        origin + offset + glm::vec2{static_cast<float>(column) * (cell.x + gap.x),
                                                    static_cast<float>(row) * (cell.y + gap.y)};
                }
            }

            // Turns the parent-relative positions into surface positions and
            // records paint order (siblings by ZIndex, stable in tree order).
            void finalize(Instance &parent, const glm::vec2 parentOrigin, const Rect &clip, const glm::vec2 shift) {
                std::vector<GuiObject *> kids = visibleChildren(parent);
                std::stable_sort(kids.begin(), kids.end(), [](const GuiObject *a, const GuiObject *b) {
                    return a->zIndex() < b->zIndex();
                });
                for (GuiObject *kid : kids) {
                    GuiLayout &state = kid->layoutState();
                    state.position = parentOrigin + state.position + shift;
                    state.clip = clip;
                    const std::size_t index = order_.size();
                    order_.push_back({kid, clip});
                    Rect childClip = clip;
                    if (kid->clipsDescendants() || kid->isScrolling())
                        childClip = clip.intersect(kid->absoluteRect());
                    finalize(*kid, state.position, childClip,
                             kid->isScrolling() ? -kid->canvasPosition() : glm::vec2{0.0f});
                    order_[index].subtreeSize = order_.size() - index;
                }
            }

            FontLibrary &fonts_;
            std::vector<DrawEntry> order_;
        };
    }

    // Padding scale is a fraction of the padded object's own size.
    Insets paddingInsets(const Instance &owner, const glm::vec2 size) {
        if (const auto *padding = firstChildOf<UIPadding>(owner))
            return {padding->left.resolve(size.x), padding->right.resolve(size.x),
                    padding->top.resolve(size.y), padding->bottom.resolve(size.y)};
        if (const auto *object = dynamic_cast<const GuiObject *>(&owner))
            return {object->styleUDim(StyleProp::PaddingLeft).resolve(size.x),
                    object->styleUDim(StyleProp::PaddingRight).resolve(size.x),
                    object->styleUDim(StyleProp::PaddingTop).resolve(size.y),
                    object->styleUDim(StyleProp::PaddingBottom).resolve(size.y)};
        return {};
    }

    std::vector<DrawEntry> layoutScreen(ScreenGui &screen, const Rect &surface, FontLibrary &fonts) {
        LayoutPass pass{fonts};
        return pass.run(screen, surface);
    }
}
