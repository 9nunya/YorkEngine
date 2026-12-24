#include "engine/ui/ui_types.hxx"
#include "util/parse_number.hxx"

#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <string>
#include <vector>

namespace york::engine::ui {
    namespace {
        constexpr std::array<std::string_view, 4> automaticSizeNames{"None", "X", "Y", "XY"};
        constexpr std::array<std::string_view, 3> textXAlignmentNames{"Left", "Center", "Right"};
        constexpr std::array<std::string_view, 3> textYAlignmentNames{"Top", "Center", "Bottom"};
        constexpr std::array<std::string_view, 2> textTruncateNames{"None", "AtEnd"};
        constexpr std::array<std::string_view, 4> scaleTypeNames{"Stretch", "Slice", "Fit", "Crop"};
        constexpr std::array<std::string_view, 2> fillDirectionNames{"Horizontal", "Vertical"};
        constexpr std::array<std::string_view, 3> horizontalAlignmentNames{"Left", "Center", "Right"};
        constexpr std::array<std::string_view, 3> verticalAlignmentNames{"Top", "Center", "Bottom"};
        constexpr std::array<std::string_view, 2> sortOrderNames{"LayoutOrder", "Name"};
        constexpr std::array<std::string_view, 2> aspectTypeNames{"FitWithinMaxSize", "ScaleWithParentSize"};
        constexpr std::array<std::string_view, 2> dominantAxisNames{"Width", "Height"};

        const EnumInfo automaticSizeInfo{"AutomaticSize", automaticSizeNames};
        const EnumInfo textXAlignmentInfo{"TextXAlignment", textXAlignmentNames};
        const EnumInfo textYAlignmentInfo{"TextYAlignment", textYAlignmentNames};
        const EnumInfo textTruncateInfo{"TextTruncate", textTruncateNames};
        const EnumInfo scaleTypeInfo{"ScaleType", scaleTypeNames};
        const EnumInfo fillDirectionInfo{"FillDirection", fillDirectionNames};
        const EnumInfo horizontalAlignmentInfo{"HorizontalAlignment", horizontalAlignmentNames};
        const EnumInfo verticalAlignmentInfo{"VerticalAlignment", verticalAlignmentNames};
        const EnumInfo sortOrderInfo{"SortOrder", sortOrderNames};
        const EnumInfo aspectTypeInfo{"AspectType", aspectTypeNames};
        const EnumInfo dominantAxisInfo{"DominantAxis", dominantAxisNames};

        const std::array<const EnumInfo *, 11> everyEnum{
            &automaticSizeInfo, &textXAlignmentInfo, &textYAlignmentInfo, &textTruncateInfo,
            &scaleTypeInfo, &fillDirectionInfo, &horizontalAlignmentInfo, &verticalAlignmentInfo,
            &sortOrderInfo, &aspectTypeInfo, &dominantAxisInfo,
        };

        [[nodiscard]] std::string lowered(const std::string_view text) {
            std::string result{text};
            for (char &c : result)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return result;
        }

        [[nodiscard]] std::optional<int> hexDigit(const char c) {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return std::nullopt;
        }

        [[nodiscard]] std::optional<ParsedColor> parseHex(const std::string_view digits) {
            std::array<int, 8> value{};
            if (digits.size() != 3 && digits.size() != 4 && digits.size() != 6 && digits.size() != 8)
                return std::nullopt;
            for (std::size_t i = 0; i < digits.size(); ++i) {
                const auto digit = hexDigit(digits[i]);
                if (!digit) return std::nullopt;
                value[i] = *digit;
            }
            const bool shortForm = digits.size() <= 4;
            const auto channel = [&](const std::size_t index) {
                return shortForm ? value[index] * 17 : value[index * 2] * 16 + value[index * 2 + 1];
            };
            ParsedColor color;
            color.rgb = {static_cast<float>(channel(0)) / 255.0f, static_cast<float>(channel(1)) / 255.0f,
                         static_cast<float>(channel(2)) / 255.0f};
            if (digits.size() == 4 || digits.size() == 8)
                color.alpha = static_cast<float>(channel(3)) / 255.0f;
            return color;
        }

        // Splits "a, b, c" or "a b c / d" into numbers; a trailing '%' scales by 1/100.
        [[nodiscard]] std::optional<std::vector<float>> parseNumberList(std::string_view inside) {
            std::vector<float> values;
            std::size_t position = 0;
            while (position < inside.size()) {
                while (position < inside.size() &&
                       (std::isspace(static_cast<unsigned char>(inside[position])) || inside[position] == ',' ||
                        inside[position] == '/'))
                    ++position;
                if (position >= inside.size()) break;
                std::size_t end = position;
                while (end < inside.size() && !std::isspace(static_cast<unsigned char>(inside[end])) &&
                       inside[end] != ',' && inside[end] != '/')
                    ++end;
                std::string_view token = inside.substr(position, end - position);
                bool percent = false;
                if (!token.empty() && token.back() == '%') {
                    percent = true;
                    token.remove_suffix(1);
                }
                float number{};
                const auto [stop, error] = util::parseNumber(token.data(), token.data() + token.size(), number);
                if (error != std::errc{} || stop != token.data() + token.size()) return std::nullopt;
                values.push_back(percent ? number / 100.0f : number);
                position = end;
            }
            return values;
        }

        struct NamedColor {
            std::string_view name;
            std::uint32_t rgb;
        };

        constexpr NamedColor namedColors[] = {
            {"black", 0x000000}, {"white", 0xffffff}, {"red", 0xff0000}, {"green", 0x008000},
            {"lime", 0x00ff00}, {"blue", 0x0000ff}, {"yellow", 0xffff00}, {"cyan", 0x00ffff},
            {"aqua", 0x00ffff}, {"magenta", 0xff00ff}, {"fuchsia", 0xff00ff}, {"gray", 0x808080},
            {"grey", 0x808080}, {"silver", 0xc0c0c0}, {"maroon", 0x800000}, {"olive", 0x808000},
            {"navy", 0x000080}, {"purple", 0x800080}, {"teal", 0x008080}, {"orange", 0xffa500},
            {"pink", 0xffc0cb}, {"brown", 0xa52a2a}, {"gold", 0xffd700}, {"crimson", 0xdc143c},
            {"coral", 0xff7f50}, {"indigo", 0x4b0082}, {"violet", 0xee82ee}, {"tomato", 0xff6347},
            {"darkgray", 0xa9a9a9}, {"darkgrey", 0xa9a9a9}, {"lightgray", 0xd3d3d3}, {"lightgrey", 0xd3d3d3},
        };
    }

    template <> const EnumInfo &enumInfo<AutomaticSize>() { return automaticSizeInfo; }
    template <> const EnumInfo &enumInfo<TextXAlignment>() { return textXAlignmentInfo; }
    template <> const EnumInfo &enumInfo<TextYAlignment>() { return textYAlignmentInfo; }
    template <> const EnumInfo &enumInfo<TextTruncate>() { return textTruncateInfo; }
    template <> const EnumInfo &enumInfo<ScaleType>() { return scaleTypeInfo; }
    template <> const EnumInfo &enumInfo<FillDirection>() { return fillDirectionInfo; }
    template <> const EnumInfo &enumInfo<HorizontalAlignment>() { return horizontalAlignmentInfo; }
    template <> const EnumInfo &enumInfo<VerticalAlignment>() { return verticalAlignmentInfo; }
    template <> const EnumInfo &enumInfo<SortOrder>() { return sortOrderInfo; }
    template <> const EnumInfo &enumInfo<AspectType>() { return aspectTypeInfo; }
    template <> const EnumInfo &enumInfo<DominantAxis>() { return dominantAxisInfo; }

    std::span<const EnumInfo *const> allEnums() { return everyEnum; }

    std::optional<ParsedColor> parseColor(const std::string_view text) {
        std::string_view trimmed = text;
        while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.front()))) trimmed.remove_prefix(1);
        while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.back()))) trimmed.remove_suffix(1);
        if (trimmed.empty()) return std::nullopt;
        if (trimmed.front() == '#') return parseHex(trimmed.substr(1));

        const std::string name = lowered(trimmed);
        if (name == "transparent") return ParsedColor{{0.0f, 0.0f, 0.0f}, 0.0f};
        const bool functional = name.starts_with("rgb(") || name.starts_with("rgba(");
        if (functional && name.back() == ')') {
            const auto open = name.find('(');
            const auto values = parseNumberList(std::string_view{name}.substr(open + 1, name.size() - open - 2));
            if (!values || values->size() < 3 || values->size() > 4) return std::nullopt;
            // Percent channels were already divided by 100; plain numbers are 0..255.
            const auto firstEnd = name.find_first_of(" ,/", open + 1);
            const bool percentChannels = firstEnd != std::string::npos && name[firstEnd - 1] == '%';
            ParsedColor color;
            for (int i = 0; i < 3; ++i)
                color.rgb[i] = std::clamp(percentChannels ? (*values)[i] : (*values)[i] / 255.0f, 0.0f, 1.0f);
            if (values->size() == 4) color.alpha = std::clamp((*values)[3], 0.0f, 1.0f);
            return color;
        }
        for (const NamedColor &named : namedColors) {
            if (named.name != name) continue;
            return ParsedColor{{static_cast<float>((named.rgb >> 16) & 0xff) / 255.0f,
                                static_cast<float>((named.rgb >> 8) & 0xff) / 255.0f,
                                static_cast<float>(named.rgb & 0xff) / 255.0f}, 1.0f};
        }
        return std::nullopt;
    }

    float srgbToLinear(const float value) noexcept {
        return value <= 0.04045f ? value / 12.92f : std::pow((value + 0.055f) / 1.055f, 2.4f);
    }

    glm::vec3 srgbToLinear(const glm::vec3 value) noexcept {
        return {srgbToLinear(value.x), srgbToLinear(value.y), srgbToLinear(value.z)};
    }
}
