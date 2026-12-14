#include "engine/ui/ui_painter.hxx"

#include <algorithm>
#include <cmath>

namespace york::engine::ui {
    namespace {
        constexpr float kScrollBarMinimumThumb = 24.0f;

        template <typename T>
        [[nodiscard]] T *firstChildOf(const Instance &parent) {
            for (Instance *child : parent.children())
                if (auto *typed = dynamic_cast<T *>(child))
                    return typed;
            return nullptr;
        }

        [[nodiscard]] glm::vec4 linearColor(const glm::vec3 srgb, const float alpha) {
            return {srgbToLinear(srgb), alpha};
        }

        class Painter {
        public:
            Painter(const PaintContext &context, types::UiDrawData &out) : context_{context}, out_{out} {}

            void paint(const std::vector<DrawEntry> &entries) {
                struct Pending {
                    std::size_t end;
                    const GuiObject *frame;
                    Rect clip;
                };
                std::vector<Pending> bars;
                for (std::size_t i = 0; i < entries.size(); ++i) {
                    // Scroll bars sit on top of everything inside their frame.
                    while (!bars.empty() && bars.back().end <= i) {
                        paintScrollBars(*bars.back().frame, bars.back().clip);
                        bars.pop_back();
                    }
                    const DrawEntry &entry = entries[i];
                    paintObject(*entry.object, entry.clip);
                    if (entry.object->isScrolling())
                        bars.push_back({i + entry.subtreeSize, entry.object,
                                        entry.clip.intersect(entry.object->absoluteRect())});
                }
                while (!bars.empty()) {
                    paintScrollBars(*bars.back().frame, bars.back().clip);
                    bars.pop_back();
                }
            }

        private:
            struct Quad {
                Rect rect;
                glm::vec2 uvMin{0.0f};
                glm::vec2 uvMax{1.0f};
                glm::vec4 color{1.0f};
                float mode{types::UiMode::Fill};
                float radius{};
                float stroke{};
                std::uint32_t texture{};
                // The element the quad is part of, for the rounded-corner distance.
                Rect element;
            };

            [[nodiscard]] types::UiBatch &batchFor(const std::uint32_t texture, const Rect &clip) {
                const float scale = out_.scale;
                const glm::vec2 surface = out_.surfaceSize * scale;
                const glm::vec2 low = glm::clamp(glm::floor(clip.min * scale), glm::vec2{0.0f}, surface);
                const glm::vec2 high = glm::clamp(glm::ceil(clip.max * scale), glm::vec2{0.0f}, surface);
                const auto x = static_cast<std::int32_t>(low.x);
                const auto y = static_cast<std::int32_t>(low.y);
                const auto width = static_cast<std::uint32_t>(std::max(high.x - low.x, 0.0f));
                const auto height = static_cast<std::uint32_t>(std::max(high.y - low.y, 0.0f));
                if (!out_.batches.empty()) {
                    types::UiBatch &last = out_.batches.back();
                    if (last.texture == texture && last.x == x && last.y == y && last.width == width &&
                        last.height == height)
                        return last;
                }
                out_.batches.push_back({static_cast<std::uint32_t>(out_.indices.size()), 0, texture, x, y, width, height});
                return out_.batches.back();
            }

            void emit(const Quad &quad, const Rect &clip) {
                // A turned quad is culled by the box it sweeps.
                Rect bounds = quad.rect;
                if (turn_ != 0.0f) {
                    const glm::vec2 middle = (quad.rect.min + quad.rect.max) * 0.5f;
                    const float reach = glm::length(quad.rect.size()) * 0.5f;
                    const glm::vec2 moved = turned(middle);
                    bounds = {moved - glm::vec2{reach}, moved + glm::vec2{reach}};
                }
                const Rect visible = bounds.intersect(clip);
                if (visible.empty() || quad.color.a <= 0.0f)
                    return;
                // The shader smooths the outline over about one framebuffer pixel;
                // rounded shapes get that much room around them.
                const bool rounded = quad.radius > 0.0f || quad.mode == types::UiMode::Stroke;
                const float grow = rounded ? 1.0f / out_.scale : 0.0f;
                const Rect geometry{quad.rect.min - glm::vec2{grow}, quad.rect.max + glm::vec2{grow}};
                const glm::vec2 size = quad.rect.size();
                const glm::vec2 uvPerPixel = size.x > 0.0f && size.y > 0.0f ? (quad.uvMax - quad.uvMin) / size
                                                                            : glm::vec2{0.0f};
                const glm::vec2 uvMin = quad.uvMin - uvPerPixel * grow;
                const glm::vec2 uvMax = quad.uvMax + uvPerPixel * grow;
                const glm::vec2 center = (quad.element.min + quad.element.max) * 0.5f;
                const glm::vec2 half = quad.element.size() * 0.5f;

                const auto base = static_cast<std::uint32_t>(out_.vertices.size());
                const glm::vec2 corners[4]{geometry.min, {geometry.max.x, geometry.min.y}, geometry.max,
                                           {geometry.min.x, geometry.max.y}};
                const glm::vec2 uvs[4]{uvMin, {uvMax.x, uvMin.y}, uvMax, {uvMin.x, uvMax.y}};
                for (int i = 0; i < 4; ++i)
                    out_.vertices.push_back({turned(corners[i]), uvs[i], quad.color,
                                             {corners[i] - center, half},
                                             {quad.radius, quad.stroke, quad.mode, 0.0f}});
                // Batches are keyed on the visible clip, so a quad never draws outside it.
                types::UiBatch &batch = batchFor(quad.texture, clip);
                for (const std::uint32_t offset : {0u, 1u, 2u, 0u, 2u, 3u})
                    out_.indices.push_back(base + offset);
                batch.indexCount += 6;
            }

            // `point` turned by the object's Rotation about its centre.
            [[nodiscard]] glm::vec2 turned(const glm::vec2 point) const {
                if (turn_ == 0.0f)
                    return point;
                const float c = std::cos(turn_), s = std::sin(turn_);
                const glm::vec2 d = point - pivot_;
                return pivot_ + glm::vec2{c * d.x - s * d.y, s * d.x + c * d.y};
            }

            void paintObject(const GuiObject &object, const Rect &clip) {
                const Rect rect = object.absoluteRect();
                turn_ = glm::radians(object.rotation());
                pivot_ = (rect.min + rect.max) * 0.5f;
                if (rect.empty())
                    return;
                const float opacity = groupOpacity(object);
                if (opacity <= 0.0f)
                    return;

                float radius = 0.0f;
                const float shortSide = std::min(rect.size().x, rect.size().y);
                if (const UICorner *corner = object.corner())
                    radius = corner->cornerRadius.resolve(shortSide);
                else
                    radius = object.styleUDim(StyleProp::CornerRadius).resolve(shortSide);
                radius = std::clamp(radius, 0.0f, shortSide * 0.5f);

                const float backgroundAlpha = (1.0f - object.backgroundTransparency()) * opacity;
                if (backgroundAlpha > 0.0f) {
                    Quad quad;
                    quad.rect = quad.element = rect;
                    quad.color = linearColor(object.backgroundColor3(), backgroundAlpha);
                    quad.radius = radius;
                    emit(quad, clip);
                }

                if (object.hasImage())
                    paintImage(object, rect, radius, opacity, clip);

                float borderWidth = static_cast<float>(object.styleNumber(StyleProp::BorderSizePixel));
                glm::vec3 borderColor = object.styleColor(StyleProp::BorderColor3);
                float borderTransparency = static_cast<float>(object.styleNumber(StyleProp::BorderTransparency));
                if (const UIStroke *stroke = object.stroke(); stroke != nullptr && stroke->enabled) {
                    borderWidth = stroke->thickness;
                    borderColor = stroke->color;
                    borderTransparency = stroke->transparency;
                }
                if (borderWidth > 0.0f) {
                    Quad quad;
                    quad.rect = quad.element = rect;
                    quad.color = linearColor(borderColor, (1.0f - borderTransparency) * opacity);
                    quad.mode = types::UiMode::Stroke;
                    quad.radius = radius;
                    quad.stroke = borderWidth;
                    emit(quad, clip);
                }

                if (object.hasText())
                    paintText(object, rect, opacity, clip);
            }

            void paintImage(const GuiObject &object, const Rect &rect, const float radius, const float opacity,
                            const Rect &clip) {
                if (object.image().empty() || !context_.image)
                    return;
                const auto info = context_.image(object.image());
                if (!info || info->width <= 0 || info->height <= 0)
                    return;
                const glm::vec4 color = linearColor(object.styleColor(StyleProp::ImageColor3),
                                                    (1.0f - static_cast<float>(object.styleNumber(StyleProp::ImageTransparency))) *
                                                        opacity);
                const glm::vec2 source{static_cast<float>(info->width), static_cast<float>(info->height)};
                const glm::vec2 size = rect.size();

                Quad quad;
                quad.texture = info->texture;
                quad.color = color;
                quad.element = rect;
                quad.radius = radius;

                switch (object.scaleType()) {
                    case ScaleType::Stretch:
                        quad.rect = rect;
                        emit(quad, clip);
                        break;
                    case ScaleType::Fit: {
                        const float factor = std::min(size.x / source.x, size.y / source.y);
                        const glm::vec2 fitted = source * factor;
                        const glm::vec2 origin = rect.min + (size - fitted) * 0.5f;
                        quad.rect = Rect::fromPositionSize(origin, fitted);
                        emit(quad, clip);
                        break;
                    }
                    case ScaleType::Crop: {
                        const float factor = std::max(size.x / source.x, size.y / source.y);
                        const glm::vec2 visible = size / (source * factor);
                        quad.rect = rect;
                        quad.uvMin = (glm::vec2{1.0f} - visible) * 0.5f;
                        quad.uvMax = quad.uvMin + visible;
                        emit(quad, clip);
                        break;
                    }
                    case ScaleType::Slice:
                        paintSlices(quad, object.sliceInsets(), source, rect, clip);
                        break;
                }
            }

            // Nine quads: corners keep their pixel size, edges and the middle stretch.
            void paintSlices(Quad quad, const glm::vec4 insets, const glm::vec2 source, const Rect &rect,
                             const Rect &clip) {
                const glm::vec2 size = rect.size();
                // Source insets (left, top, right, bottom) in image pixels, shrunk
                // when the element is smaller than its corners.
                float left = std::min(insets.x, source.x);
                float right = std::min(insets.z, source.x - left);
                float top = std::min(insets.y, source.y);
                float bottom = std::min(insets.w, source.y - top);
                const float horizontalFit = left + right > size.x && left + right > 0.0f ? size.x / (left + right) : 1.0f;
                const float verticalFit = top + bottom > size.y && top + bottom > 0.0f ? size.y / (top + bottom) : 1.0f;
                const float destLeft = left * horizontalFit;
                const float destRight = right * horizontalFit;
                const float destTop = top * verticalFit;
                const float destBottom = bottom * verticalFit;

                const float xs[4]{rect.min.x, rect.min.x + destLeft, rect.max.x - destRight, rect.max.x};
                const float ys[4]{rect.min.y, rect.min.y + destTop, rect.max.y - destBottom, rect.max.y};
                const float us[4]{0.0f, left / source.x, 1.0f - right / source.x, 1.0f};
                const float vs[4]{0.0f, top / source.y, 1.0f - bottom / source.y, 1.0f};
                for (int row = 0; row < 3; ++row) {
                    for (int column = 0; column < 3; ++column) {
                        quad.rect = {{xs[column], ys[row]}, {xs[column + 1], ys[row + 1]}};
                        if (quad.rect.empty())
                            continue;
                        quad.uvMin = {us[column], vs[row]};
                        quad.uvMax = {us[column + 1], vs[row + 1]};
                        emit(quad, clip);
                    }
                }
            }

            void paintText(const GuiObject &object, const Rect &rect, const float opacity, const Rect &clip) {
                const Insets padding = paddingInsets(object, rect.size());
                const Rect area{rect.min + glm::vec2{padding.left, padding.top},
                                rect.max - glm::vec2{padding.right, padding.bottom}};
                const bool isBox = object.kind() == GuiObject::Kind::TextBox;
                const Rect textClip = isBox ? clip.intersect(area) : clip;
                const FontFace &face = context_.fonts.resolve(object.font());
                const float alpha = (1.0f - object.textTransparency()) * opacity;
                const glm::vec4 color = linearColor(object.textColor3(), alpha);

                const GuiLayout &state = object.layoutState();
                TextLayout placeholder;
                const TextLayout *layout = &state.text;
                float pixelSize = state.textSize;
                glm::vec4 drawColor = color;
                if (isBox && object.text().empty()) {
                    // The hint is shown in place of empty text, dimmed.
                    pixelSize = object.textSize();
                    TextLayoutOptions options;
                    options.pixelSize = pixelSize;
                    placeholder = layoutText(face, object.placeholderText(), options);
                    layout = &placeholder;
                    drawColor.a *= 0.5f;
                }

                float scrollX = 0.0f;
                if (isBox && object.focused()) {
                    const float caretX = caretOffset(*layout, object.caret());
                    scrollX = std::min(0.0f, area.size().x - 2.0f - caretX);
                }

                if (!layout->lines.empty())
                    paintLines(face, *layout, area, object, pixelSize, scrollX, drawColor, textClip);

                if (isBox && object.focused()) {
                    const float blink = std::fmod(static_cast<float>(context_.time), 1.0f);
                    if (blink < 0.6f) {
                        const FontMetrics metrics = face.metrics(pixelSize);
                        glm::vec2 pen{area.min.x, area.min.y + (area.size().y - metrics.lineHeight()) * 0.5f + metrics.ascent};
                        if (!state.text.lines.empty())
                            pen = linePenOrigin(state.text, 0, area, object.textXAlignment(), object.textYAlignment());
                        const float x = pen.x + scrollX + caretOffset(state.text, object.caret());
                        Quad caret;
                        caret.rect = caret.element = {{x, pen.y - metrics.ascent}, {x + 1.0f, pen.y + metrics.descent}};
                        caret.color = linearColor(object.textColor3(), opacity);
                        emit(caret, textClip);
                    }
                }
            }

            // Pen x of the glyph at `index` (codepoints) on the first line.
            [[nodiscard]] static float caretOffset(const TextLayout &layout, const std::size_t index) {
                if (layout.lines.empty())
                    return 0.0f;
                const TextLine &line = layout.lines.front();
                for (std::size_t i = 0; i < line.glyphCount; ++i) {
                    const PlacedGlyph &glyph = layout.glyphs[line.firstGlyph + i];
                    if (glyph.sourceIndex >= index)
                        return glyph.x;
                }
                return line.width;
            }

            void paintLines(const FontFace &face, const TextLayout &layout, const Rect &area, const GuiObject &object,
                            const float pixelSize, const float scrollX, const glm::vec4 color, const Rect &clip) {
                const float scale = out_.scale;
                const int rasterSize = std::max(1, static_cast<int>(std::lround(pixelSize * scale)));
                const std::uint32_t faceId = context_.fonts.faceId(face);
                for (std::size_t i = 0; i < layout.lines.size(); ++i) {
                    const TextLine &line = layout.lines[i];
                    const glm::vec2 pen = linePenOrigin(layout, i, area, object.textXAlignment(), object.textYAlignment());
                    for (std::size_t g = 0; g < line.glyphCount; ++g) {
                        const PlacedGlyph &placed = layout.glyphs[line.firstGlyph + g];
                        const AtlasGlyph &glyph = context_.atlas.get(face, faceId, placed.codepoint, rasterSize);
                        if (glyph.size.x <= 0.0f || glyph.size.y <= 0.0f)
                            continue;
                        // Glyph origins snap to whole framebuffer pixels so text stays sharp.
                        const float x = std::floor((pen.x + scrollX + placed.x) * scale + 0.5f) + glyph.offset.x;
                        const float y = std::floor(pen.y * scale + 0.5f) + glyph.offset.y;
                        Quad quad;
                        quad.rect = {{x / scale, y / scale}, {(x + glyph.size.x) / scale, (y + glyph.size.y) / scale}};
                        quad.element = quad.rect;
                        quad.uvMin = glyph.uvMin;
                        quad.uvMax = glyph.uvMax;
                        quad.color = color;
                        quad.mode = types::UiMode::Glyph;
                        quad.texture = kAtlasTextureBase + glyph.page;
                        emit(quad, clip);
                    }
                }
            }

            void paintScrollBars(const GuiObject &frame, const Rect &clip) {
                turn_ = 0.0f;
                const float opacity = groupOpacity(frame);
                const ScrollBarGeometry bars = scrollBars(frame);
                const auto draw = [&](const std::optional<Rect> &rect, const glm::vec4 color) {
                    if (!rect)
                        return;
                    Quad quad;
                    quad.rect = quad.element = *rect;
                    quad.radius = std::min(rect->size().x, rect->size().y) * 0.5f;
                    quad.color = color;
                    emit(quad, clip);
                };
                const glm::vec4 track{0.0f, 0.0f, 0.0f, 0.25f * opacity};
                const glm::vec4 thumb{1.0f, 1.0f, 1.0f, 0.55f * opacity};
                draw(bars.verticalTrack, track);
                draw(bars.verticalThumb, thumb);
                draw(bars.horizontalTrack, track);
                draw(bars.horizontalThumb, thumb);
            }

            const PaintContext &context_;
            types::UiDrawData &out_;
            float turn_{};
            glm::vec2 pivot_{};
        };
    }

    ScrollBarGeometry scrollBars(const GuiObject &frame) {
        ScrollBarGeometry result;
        const float thickness = frame.scrollBarThickness();
        if (!frame.isScrolling() || thickness <= 0.0f)
            return result;
        const Rect rect = frame.absoluteRect();
        const glm::vec2 size = rect.size();
        const glm::vec2 canvas = frame.absoluteCanvasSize();
        const glm::vec2 maximum = frame.maxCanvasPosition();
        const glm::vec2 position = glm::clamp(frame.canvasPosition(), glm::vec2{0.0f}, maximum);
        const bool vertical = maximum.y > 0.5f;
        const bool horizontal = maximum.x > 0.5f;

        if (vertical) {
            const float length = size.y - (horizontal ? thickness : 0.0f);
            result.verticalTrack = Rect{{rect.max.x - thickness, rect.min.y}, {rect.max.x, rect.min.y + length}};
            const float thumb = std::clamp(length * size.y / canvas.y, std::min(kScrollBarMinimumThumb, length), length);
            const float top = rect.min.y + (position.y / maximum.y) * (length - thumb);
            result.verticalThumb = Rect{{rect.max.x - thickness, top}, {rect.max.x, top + thumb}};
        }
        if (horizontal) {
            const float length = size.x - (vertical ? thickness : 0.0f);
            result.horizontalTrack = Rect{{rect.min.x, rect.max.y - thickness}, {rect.min.x + length, rect.max.y}};
            const float thumb = std::clamp(length * size.x / canvas.x, std::min(kScrollBarMinimumThumb, length), length);
            const float left = rect.min.x + (position.x / maximum.x) * (length - thumb);
            result.horizontalThumb = Rect{{left, rect.max.y - thickness}, {left + thumb, rect.max.y}};
        }
        return result;
    }

    float groupOpacity(const GuiObject &object) {
        float opacity = object.opacity();
        for (const Instance *ancestor = object.parent(); ancestor != nullptr; ancestor = ancestor->parent())
            if (const auto *parent = dynamic_cast<const GuiObject *>(ancestor))
                opacity *= parent->opacity();
        return opacity;
    }

    void paintObjects(const std::vector<DrawEntry> &entries, const PaintContext &context, types::UiDrawData &out) {
        Painter painter{context, out};
        painter.paint(entries);
    }
}
