#ifndef YORK_ENGINE_UI_TYPES_HXX
#define YORK_ENGINE_UI_TYPES_HXX

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <span>
#include <string>
#include <string_view>

#include <glm/glm.hpp>

namespace york::engine::ui {
    // One axis of a UDim2: `scale` is a fraction of the parent, `offset` is in
    // pixels. Both add up, so {0.5, -10} is "half the parent, minus 10 px".
    struct UDim {
        float scale{};
        float offset{};

        [[nodiscard]] constexpr float resolve(const float parent) const noexcept {
            return scale * parent + offset;
        }
        [[nodiscard]] constexpr UDim lerp(const UDim goal, const float alpha) const noexcept {
            return {scale + (goal.scale - scale) * alpha, offset + (goal.offset - offset) * alpha};
        }
        friend constexpr UDim operator+(const UDim a, const UDim b) noexcept {
            return {a.scale + b.scale, a.offset + b.offset};
        }
        friend constexpr UDim operator-(const UDim a, const UDim b) noexcept {
            return {a.scale - b.scale, a.offset - b.offset};
        }
        friend constexpr bool operator==(const UDim a, const UDim b) noexcept {
            return a.scale == b.scale && a.offset == b.offset;
        }
    };

    struct UDim2 {
        UDim x;
        UDim y;

        [[nodiscard]] static constexpr UDim2 fromScale(const float xScale, const float yScale) noexcept {
            return {{xScale, 0.0f}, {yScale, 0.0f}};
        }
        [[nodiscard]] static constexpr UDim2 fromOffset(const float xOffset, const float yOffset) noexcept {
            return {{0.0f, xOffset}, {0.0f, yOffset}};
        }
        [[nodiscard]] constexpr glm::vec2 resolve(const glm::vec2 parent) const noexcept {
            return {x.resolve(parent.x), y.resolve(parent.y)};
        }
        [[nodiscard]] constexpr UDim2 lerp(const UDim2 goal, const float alpha) const noexcept {
            return {x.lerp(goal.x, alpha), y.lerp(goal.y, alpha)};
        }
        friend constexpr UDim2 operator+(const UDim2 a, const UDim2 b) noexcept {
            return {a.x + b.x, a.y + b.y};
        }
        friend constexpr UDim2 operator-(const UDim2 a, const UDim2 b) noexcept {
            return {a.x - b.x, a.y - b.y};
        }
        friend constexpr bool operator==(const UDim2 a, const UDim2 b) noexcept {
            return a.x == b.x && a.y == b.y;
        }
    };

    // Axis-aligned rectangle in surface pixels (top-left origin, +Y down).
    struct Rect {
        glm::vec2 min{};
        glm::vec2 max{};

        [[nodiscard]] static Rect fromPositionSize(const glm::vec2 position, const glm::vec2 size) noexcept {
            return {position, position + size};
        }
        [[nodiscard]] glm::vec2 size() const noexcept { return max - min; }
        [[nodiscard]] bool empty() const noexcept { return max.x <= min.x || max.y <= min.y; }
        [[nodiscard]] bool contains(const glm::vec2 point) const noexcept {
            return point.x >= min.x && point.x < max.x && point.y >= min.y && point.y < max.y;
        }
        [[nodiscard]] Rect intersect(const Rect &other) const noexcept {
            const Rect result{glm::max(min, other.min), glm::min(max, other.max)};
            return result.empty() ? Rect{result.min, result.min} : result;
        }
        friend bool operator==(const Rect &a, const Rect &b) noexcept { return a.min == b.min && a.max == b.max; }
    };

    // UI values come from scripts and scene files; setters reject NaN and
    // infinities so layout can rely on finite numbers.
    inline void requireFinite(const float value, const char *what) {
        if (!std::isfinite(value))
            throw std::invalid_argument(std::string{what} + " must be finite");
    }
    inline void requireFinite(const UDim2 value, const char *what) {
        requireFinite(value.x.scale, what);
        requireFinite(value.x.offset, what);
        requireFinite(value.y.scale, what);
        requireFinite(value.y.offset, what);
    }

    enum class AutomaticSize : std::uint8_t { None, X, Y, XY };
    enum class TextXAlignment : std::uint8_t { Left, Center, Right };
    enum class TextYAlignment : std::uint8_t { Top, Center, Bottom };
    enum class TextTruncate : std::uint8_t { None, AtEnd };
    enum class ScaleType : std::uint8_t { Stretch, Slice, Fit, Crop };
    enum class FillDirection : std::uint8_t { Horizontal, Vertical };
    enum class HorizontalAlignment : std::uint8_t { Left, Center, Right };
    enum class VerticalAlignment : std::uint8_t { Top, Center, Bottom };
    enum class SortOrder : std::uint8_t { LayoutOrder, Name };
    enum class AspectType : std::uint8_t { FitWithinMaxSize, ScaleWithParentSize };
    enum class DominantAxis : std::uint8_t { Width, Height };

    // Names of one enum's items in declaration order, shared by the reflection
    // table (Inspector, scenes) and the Luau Enum table.
    struct EnumInfo {
        std::string_view typeName;
        std::span<const std::string_view> names;
    };

    template <typename E>
    [[nodiscard]] const EnumInfo &enumInfo();

    template <typename E>
    [[nodiscard]] std::string_view enumName(const E value) {
        return enumInfo<E>().names[static_cast<std::size_t>(value)];
    }

    template <typename E>
    [[nodiscard]] std::optional<E> enumFromName(const std::string_view name) {
        const auto &names = enumInfo<E>().names;
        for (std::size_t i = 0; i < names.size(); ++i)
            if (names[i] == name)
                return static_cast<E>(i);
        return std::nullopt;
    }

    // Every UI enum, for installing the Luau Enum table.
    [[nodiscard]] std::span<const EnumInfo *const> allEnums();

    // ---- colour ----------------------------------------------------------

    // Straight colour with alpha; `rgb` is sRGB in 0..1 like Color3.
    struct ParsedColor {
        glm::vec3 rgb{};
        float alpha{1.0f};
    };

    // CSS colour syntax: #rgb, #rgba, #rrggbb, #rrggbbaa, rgb(...), rgba(...),
    // and the common named colours. nullopt if the text is not a colour.
    [[nodiscard]] std::optional<ParsedColor> parseColor(std::string_view text);
    [[nodiscard]] float srgbToLinear(float value) noexcept;
    [[nodiscard]] glm::vec3 srgbToLinear(glm::vec3 value) noexcept;
}

#endif // YORK_ENGINE_UI_TYPES_HXX
