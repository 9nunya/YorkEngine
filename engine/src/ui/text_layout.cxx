#include "engine/ui/text_layout.hxx"

#include <algorithm>
#include <cmath>
#include <optional>

namespace york::engine::ui {
    namespace {
        constexpr char32_t kReplacement = 0xFFFD;
        constexpr char32_t kEllipsis = 0x2026;

        // Positions of every glyph of one paragraph on a single unbounded line.
        struct Run {
            std::vector<float> x;
            std::vector<float> advance;
        };

        [[nodiscard]] Run measureRun(const FontFace &face, const std::vector<char32_t> &text,
                                     const std::size_t begin, const std::size_t end, const float size) {
            Run run;
            run.x.reserve(end - begin);
            run.advance.reserve(end - begin);
            float pen = 0.0f;
            for (std::size_t i = begin; i < end; ++i) {
                if (i > begin)
                    pen += face.kerning(text[i - 1], text[i], size);
                const float advance = face.advance(text[i], size);
                run.x.push_back(pen);
                run.advance.push_back(advance);
                pen += advance;
            }
            return run;
        }

        void emitLine(TextLayout &layout, const std::vector<char32_t> &text, const Run &run,
                      const std::size_t paragraphBegin, const std::size_t from, const std::size_t to) {
            TextLine line;
            line.firstGlyph = layout.glyphs.size();
            const float origin = from < to ? run.x[from - paragraphBegin] : 0.0f;
            float width = 0.0f;
            for (std::size_t i = from; i < to; ++i) {
                const std::size_t local = i - paragraphBegin;
                layout.glyphs.push_back({text[i], i, run.x[local] - origin});
                if (text[i] != U' ')
                    width = run.x[local] + run.advance[local] - origin;
            }
            line.glyphCount = to - from;
            line.width = width;
            layout.lines.push_back(line);
        }

        void layoutParagraph(const FontFace &face, const std::vector<char32_t> &text, const std::size_t begin,
                             const std::size_t end, const TextLayoutOptions &options, TextLayout &layout) {
            const Run run = measureRun(face, text, begin, end, options.pixelSize);
            const bool limited = options.maxWidth > 0.0f;

            if (!options.wrapped || !limited) {
                const float total = run.x.empty() ? 0.0f : run.x.back() + run.advance.back();
                if (options.truncate == TextTruncate::AtEnd && limited && total > options.maxWidth) {
                    const bool hasEllipsis = face.hasGlyph(kEllipsis);
                    const float ellipsisWidth = hasEllipsis ? face.advance(kEllipsis, options.pixelSize)
                                                            : 3.0f * face.advance(U'.', options.pixelSize);
                    std::size_t keep = 0;
                    while (keep < run.x.size() && run.x[keep] + run.advance[keep] + ellipsisWidth <= options.maxWidth)
                        ++keep;
                    emitLine(layout, text, run, begin, begin, begin + keep);
                    TextLine &line = layout.lines.back();
                    const float pen = keep > 0 ? run.x[keep - 1] + run.advance[keep - 1] : 0.0f;
                    const std::size_t dots = hasEllipsis ? 1 : 3;
                    float dotX = pen;
                    for (std::size_t i = 0; i < dots; ++i) {
                        const char32_t mark = hasEllipsis ? kEllipsis : U'.';
                        layout.glyphs.push_back({mark, begin + keep, dotX});
                        dotX += face.advance(mark, options.pixelSize);
                    }
                    line.glyphCount += dots;
                    line.width = dotX;
                    return;
                }
                emitLine(layout, text, run, begin, begin, end);
                return;
            }

            std::size_t start = begin;
            if (begin == end)
                emitLine(layout, text, run, begin, begin, begin);
            while (start < end) {
                std::size_t cursor = start;
                std::optional<std::size_t> lastSpace;
                bool overflowed = false;
                while (cursor < end) {
                    const std::size_t local = cursor - begin;
                    const float width = run.x[local] + run.advance[local] - run.x[start - begin];
                    if (text[cursor] == U' ')
                        lastSpace = cursor;
                    else if (width > options.maxWidth && cursor > start) {
                        overflowed = true;
                        break;
                    }
                    ++cursor;
                }
                if (!overflowed) {
                    emitLine(layout, text, run, begin, start, end);
                    break;
                }
                if (lastSpace && *lastSpace > start) {
                    emitLine(layout, text, run, begin, start, *lastSpace);
                    start = *lastSpace + 1;
                    while (start < end && text[start] == U' ')
                        ++start;
                } else {
                    emitLine(layout, text, run, begin, start, cursor);
                    start = cursor;
                }
            }
        }
    }

    std::vector<char32_t> decodeUtf8(const std::string_view text) {
        std::vector<char32_t> result;
        result.reserve(text.size());
        std::size_t i = 0;
        while (i < text.size()) {
            const auto lead = static_cast<unsigned char>(text[i]);
            std::size_t length = 1;
            char32_t codepoint = lead;
            if (lead >= 0xF0 && lead <= 0xF4) { length = 4; codepoint = lead & 0x07; }
            else if (lead >= 0xE0) { length = lead < 0xF0 ? 3 : 0; codepoint = lead & 0x0F; }
            else if (lead >= 0xC2) { length = lead < 0xE0 ? 2 : 0; codepoint = lead & 0x1F; }
            else if (lead >= 0x80) length = 0;

            bool valid = length != 0 && i + length <= text.size();
            for (std::size_t k = 1; valid && k < length; ++k) {
                const auto next = static_cast<unsigned char>(text[i + k]);
                valid = (next & 0xC0) == 0x80;
                codepoint = (codepoint << 6) | (next & 0x3F);
            }
            if (valid && length == 3 && (codepoint < 0x800 || (codepoint >= 0xD800 && codepoint <= 0xDFFF))) valid = false;
            if (valid && length == 4 && (codepoint < 0x10000 || codepoint > 0x10FFFF)) valid = false;
            if (!valid) {
                result.push_back(kReplacement);
                ++i;
                continue;
            }
            result.push_back(codepoint);
            i += length;
        }
        return result;
    }

    void appendUtf8(std::string &out, const char32_t codepoint) {
        if (codepoint < 0x80) {
            out += static_cast<char>(codepoint);
        } else if (codepoint < 0x800) {
            out += static_cast<char>(0xC0 | (codepoint >> 6));
            out += static_cast<char>(0x80 | (codepoint & 0x3F));
        } else if (codepoint < 0x10000) {
            out += static_cast<char>(0xE0 | (codepoint >> 12));
            out += static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (codepoint & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (codepoint >> 18));
            out += static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (codepoint & 0x3F));
        }
    }

    std::string encodeUtf8(const std::u32string_view text) {
        std::string result;
        for (const char32_t codepoint : text)
            appendUtf8(result, codepoint);
        return result;
    }

    TextLayout layoutText(const FontFace &face, const std::string_view utf8, const TextLayoutOptions &options) {
        TextLayout layout;
        const FontMetrics metrics = face.metrics(options.pixelSize);
        layout.lineHeight = metrics.lineHeight();
        layout.ascent = metrics.ascent;
        if (utf8.empty())
            return layout;

        const std::vector<char32_t> text = decodeUtf8(utf8);
        std::size_t begin = 0;
        while (begin <= text.size()) {
            std::size_t end = begin;
            while (end < text.size() && text[end] != U'\n')
                ++end;
            layoutParagraph(face, text, begin, end, options, layout);
            if (end >= text.size())
                break;
            begin = end + 1;
        }
        for (const TextLine &line : layout.lines)
            layout.bounds.x = std::max(layout.bounds.x, line.width);
        layout.bounds.y = static_cast<float>(layout.lines.size()) * layout.lineHeight;
        return layout;
    }

    float fitTextSize(const FontFace &face, const std::string_view utf8, const glm::vec2 box, const bool wrapped,
                      const float minSize, const float maxSize) {
        int low = static_cast<int>(std::ceil(minSize));
        int high = static_cast<int>(std::floor(maxSize));
        int best = low;
        while (low <= high) {
            const int mid = (low + high) / 2;
            const TextLayout layout = layoutText(face, utf8,
                {static_cast<float>(mid), box.x, wrapped, TextTruncate::None});
            if (layout.bounds.x <= box.x && layout.bounds.y <= box.y) {
                best = mid;
                low = mid + 1;
            } else {
                high = mid - 1;
            }
        }
        return static_cast<float>(best);
    }

    glm::vec2 linePenOrigin(const TextLayout &layout, const std::size_t index, const Rect &box,
                            const TextXAlignment xAlignment, const TextYAlignment yAlignment) {
        const glm::vec2 size = box.size();
        const float block = static_cast<float>(layout.lines.size()) * layout.lineHeight;
        float top = box.min.y;
        if (yAlignment == TextYAlignment::Center) top += (size.y - block) * 0.5f;
        else if (yAlignment == TextYAlignment::Bottom) top += size.y - block;

        const float width = layout.lines[index].width;
        float left = box.min.x;
        if (xAlignment == TextXAlignment::Center) left += (size.x - width) * 0.5f;
        else if (xAlignment == TextXAlignment::Right) left += size.x - width;
        return {left, top + static_cast<float>(index) * layout.lineHeight + layout.ascent};
    }
}
