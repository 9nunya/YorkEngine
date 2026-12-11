#ifndef YORK_ENGINE_UI_TEXT_LAYOUT_HXX
#define YORK_ENGINE_UI_TEXT_LAYOUT_HXX

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <glm/glm.hpp>

#include "engine/ui/font.hxx"
#include "engine/ui/ui_types.hxx"

namespace york::engine::ui {
    // Invalid UTF-8 decodes to U+FFFD, one per bad byte, so the layout never
    // throws on script-supplied text.
    [[nodiscard]] std::vector<char32_t> decodeUtf8(std::string_view text);
    [[nodiscard]] std::string encodeUtf8(std::u32string_view text);
    void appendUtf8(std::string &out, char32_t codepoint);

    struct TextLayoutOptions {
        float pixelSize{14.0f};
        // Width available to a line; <= 0 means unlimited.
        float maxWidth{0.0f};
        bool wrapped{};
        TextTruncate truncate{TextTruncate::None};
    };

    struct PlacedGlyph {
        char32_t codepoint{};
        // Index of this glyph in the source text (codepoints, not bytes).
        std::size_t sourceIndex{};
        // Pen position on the baseline, from the left edge of its line.
        float x{};
    };

    struct TextLine {
        std::size_t firstGlyph{};
        std::size_t glyphCount{};
        float width{};
    };

    struct TextLayout {
        std::vector<PlacedGlyph> glyphs;
        std::vector<TextLine> lines;
        // Width of the widest line by total height of all lines (TextBounds).
        glm::vec2 bounds{};
        float lineHeight{};
        float ascent{};
    };

    // Lays text out in a single face and size: kerning, '\n' breaks, word wrap
    // (breaking inside a word only when one word is wider than a line) and
    // truncation with an ellipsis for unwrapped text.
    [[nodiscard]] TextLayout layoutText(const FontFace &face, std::string_view utf8,
                                        const TextLayoutOptions &options);

    // Largest integer size in [minSize, maxSize] whose layout fits `box`.
    [[nodiscard]] float fitTextSize(const FontFace &face, std::string_view utf8, glm::vec2 box, bool wrapped,
                                    float minSize = 1.0f, float maxSize = 100.0f);

    // Pen origin of line `index` for text drawn inside `box`, honouring the
    // alignment: x is the line's left edge, y is its baseline.
    [[nodiscard]] glm::vec2 linePenOrigin(const TextLayout &layout, std::size_t index, const Rect &box,
                                          TextXAlignment xAlignment, TextYAlignment yAlignment);
}

#endif // YORK_ENGINE_UI_TEXT_LAYOUT_HXX
