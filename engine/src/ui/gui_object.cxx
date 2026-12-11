#include "engine/ui/gui_object.hxx"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <stdexcept>

namespace york::engine {
    namespace {
        using ui::UDim;

        const std::array<StylePropInfo, kStylePropCount> &stylePropTable() {
            static const std::array<StylePropInfo, kStylePropCount> table{{
                {StyleProp::BackgroundColor3, "BackgroundColor3", "background-color", StyleKind::Color, false,
                 glm::vec3{163.0f / 255.0f, 162.0f / 255.0f, 165.0f / 255.0f}},
                {StyleProp::BackgroundTransparency, "BackgroundTransparency", "background-transparency",
                 StyleKind::Number, false, 0.0},
                {StyleProp::TextColor3, "TextColor3", "color", StyleKind::Color, true, glm::vec3{0.0f}},
                {StyleProp::TextTransparency, "TextTransparency", "text-transparency", StyleKind::Number, true, 0.0},
                {StyleProp::Font, "Font", "font-family", StyleKind::String, true, std::string{ui::kDefaultFontName}},
                {StyleProp::TextSize, "TextSize", "font-size", StyleKind::Number, true, 14.0},
                {StyleProp::CornerRadius, "CornerRadius", "corner-radius", StyleKind::UDim, false, UDim{}},
                {StyleProp::BorderColor3, "BorderColor3", "border-color", StyleKind::Color, false, glm::vec3{0.0f}},
                {StyleProp::BorderSizePixel, "BorderSizePixel", "border-width", StyleKind::Number, false, 0.0},
                {StyleProp::BorderTransparency, "BorderTransparency", "border-transparency", StyleKind::Number,
                 false, 0.0},
                {StyleProp::PaddingLeft, "PaddingLeft", "padding-left", StyleKind::UDim, false, UDim{}},
                {StyleProp::PaddingRight, "PaddingRight", "padding-right", StyleKind::UDim, false, UDim{}},
                {StyleProp::PaddingTop, "PaddingTop", "padding-top", StyleKind::UDim, false, UDim{}},
                {StyleProp::PaddingBottom, "PaddingBottom", "padding-bottom", StyleKind::UDim, false, UDim{}},
                {StyleProp::ImageColor3, "ImageColor3", "image-color", StyleKind::Color, false, glm::vec3{1.0f}},
                {StyleProp::ImageTransparency, "ImageTransparency", "image-transparency", StyleKind::Number, false,
                 0.0},
                {StyleProp::Opacity, "Opacity", "opacity", StyleKind::Number, false, 1.0},
                {StyleProp::Transition, "Transition", "transition", StyleKind::Number, false, 0.0},
            }};
            return table;
        }

        const StyleValue kTextBoxBackground{glm::vec3{1.0f}};

        [[nodiscard]] std::string lowered(const std::string_view text) {
            std::string result{text};
            for (char &c : result)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return result;
        }

        template <typename T>
        [[nodiscard]] T *firstChildOf(const Instance &parent) {
            for (Instance *child : parent.children())
                if (auto *typed = dynamic_cast<T *>(child))
                    return typed;
            return nullptr;
        }
    }

    const StylePropInfo &stylePropInfo(const StyleProp prop) {
        return stylePropTable()[static_cast<std::size_t>(prop)];
    }

    std::optional<StyleProp> findStyleProp(const std::string_view name) {
        const std::string wanted = lowered(name);
        for (const StylePropInfo &info : stylePropTable())
            if (lowered(info.name) == wanted || info.css == wanted)
                return info.prop;
        if (wanted == "border-radius")
            return StyleProp::CornerRadius;
        return std::nullopt;
    }

    GuiObject::GuiObject(const Kind kind, std::string name)
        : Instance{{}, InstanceType::Nothing, std::move(name)}, kind_{kind} {
        // Like Roblox: buttons, text boxes and scrolling frames take the pointer.
        active_ = isButton() || kind == Kind::TextBox || kind == Kind::ScrollingFrame;
        if (kind == Kind::ScrollingFrame)
            clipsDescendants_ = true;
        if (kind == Kind::TextBox)
            textXAlignment_ = ui::TextXAlignment::Left;
    }

    GuiObject::~GuiObject() = default;

    bool GuiObject::hasClass(const std::string_view name) const {
        std::size_t position = 0;
        while (position < classNames_.size()) {
            while (position < classNames_.size() && std::isspace(static_cast<unsigned char>(classNames_[position])))
                ++position;
            std::size_t end = position;
            while (end < classNames_.size() && !std::isspace(static_cast<unsigned char>(classNames_[end])))
                ++end;
            if (end > position && std::string_view{classNames_}.substr(position, end - position) == name)
                return true;
            position = end;
        }
        return false;
    }

    void GuiObject::setPosition(const ui::UDim2 value) {
        ui::requireFinite(value, "Position");
        position_ = value;
    }

    void GuiObject::setSize(const ui::UDim2 value) {
        ui::requireFinite(value, "Size");
        size_ = value;
    }

    void GuiObject::setAnchorPoint(const glm::vec2 value) {
        ui::requireFinite(value.x, "AnchorPoint");
        ui::requireFinite(value.y, "AnchorPoint");
        anchorPoint_ = value;
    }

    void GuiObject::setText(std::string value) {
        if (value == text_)
            return;
        text_ = std::move(value);
        caret_ = std::min(caret_, ui::decodeUtf8(text_).size());
        TextChanged.fire();
    }

    void GuiObject::setSliceInsets(const glm::vec4 value) {
        for (int i = 0; i < 4; ++i) {
            ui::requireFinite(value[i], "SliceInsets");
            if (value[i] < 0.0f)
                throw std::invalid_argument("SliceInsets must not be negative");
        }
        sliceInsets_ = value;
    }

    glm::vec2 GuiObject::maxCanvasPosition() const noexcept {
        return glm::max(layout_.canvas - layout_.size, glm::vec2{0.0f});
    }

    void GuiObject::setCanvasSize(const ui::UDim2 value) {
        ui::requireFinite(value, "CanvasSize");
        canvasSize_ = value;
    }

    void GuiObject::setCanvasPosition(const glm::vec2 value) {
        ui::requireFinite(value.x, "CanvasPosition");
        ui::requireFinite(value.y, "CanvasPosition");
        // Before the first layout the range is unknown; the layout pass clamps again.
        canvasPosition_ = layout_.placed ? glm::clamp(value, glm::vec2{0.0f}, maxCanvasPosition())
                                         : glm::max(value, glm::vec2{0.0f});
    }

    void GuiObject::setScrollBarThickness(const float value) {
        ui::requireFinite(value, "ScrollBarThickness");
        scrollBarThickness_ = std::max(value, 0.0f);
    }

    const StyleValue &GuiObject::styleValue(const StyleProp prop) const {
        const StyleSlot &slot = styleSlot(prop);
        if (!std::holds_alternative<std::monostate>(slot.current))
            return slot.current;
        if (!std::holds_alternative<std::monostate>(slot.inlineValue))
            return slot.inlineValue;
        return initialStyle(prop);
    }

    const StyleValue &GuiObject::initialStyle(const StyleProp prop) const {
        if (prop == StyleProp::BackgroundColor3 && kind_ == Kind::TextBox)
            return kTextBoxBackground;
        return stylePropInfo(prop).initial;
    }

    double GuiObject::styleNumber(const StyleProp prop) const {
        return std::get<double>(styleValue(prop));
    }

    glm::vec3 GuiObject::styleColor(const StyleProp prop) const {
        return std::get<glm::vec3>(styleValue(prop));
    }

    const std::string &GuiObject::styleString(const StyleProp prop) const {
        return std::get<std::string>(styleValue(prop));
    }

    UDim GuiObject::styleUDim(const StyleProp prop) const {
        return std::get<UDim>(styleValue(prop));
    }

    bool GuiObject::hasInlineStyle(const StyleProp prop) const noexcept {
        return !std::holds_alternative<std::monostate>(styleSlot(prop).inlineValue);
    }

    void GuiObject::setInlineStyle(const StyleProp prop, StyleValue value) {
        const StylePropInfo &info = stylePropInfo(prop);
        const bool matches = (info.kind == StyleKind::Number && std::holds_alternative<double>(value)) ||
                             (info.kind == StyleKind::Color && std::holds_alternative<glm::vec3>(value)) ||
                             (info.kind == StyleKind::String && std::holds_alternative<std::string>(value)) ||
                             (info.kind == StyleKind::UDim && std::holds_alternative<UDim>(value));
        if (!matches)
            throw std::invalid_argument(std::string{info.name} + " got a value of the wrong type");
        if (auto *number = std::get_if<double>(&value)) {
            if (!std::isfinite(*number))
                throw std::invalid_argument(std::string{info.name} + " must be finite");
            switch (prop) {
                case StyleProp::BackgroundTransparency:
                case StyleProp::TextTransparency:
                case StyleProp::BorderTransparency:
                case StyleProp::ImageTransparency:
                case StyleProp::Opacity:
                    *number = std::clamp(*number, 0.0, 1.0);
                    break;
                case StyleProp::TextSize:
                    *number = std::clamp(*number, 1.0, 400.0);
                    break;
                case StyleProp::BorderSizePixel:
                case StyleProp::Transition:
                    *number = std::max(*number, 0.0);
                    break;
                default:
                    break;
            }
        }
        if (const auto *color = std::get_if<glm::vec3>(&value))
            for (int i = 0; i < 3; ++i)
                if (!std::isfinite((*color)[i]))
                    throw std::invalid_argument(std::string{info.name} + " must be finite");
        if (const auto *udim = std::get_if<UDim>(&value)) {
            ui::requireFinite(udim->scale, info.name.data());
            ui::requireFinite(udim->offset, info.name.data());
        }
        StyleSlot &slot = styleSlot(prop);
        slot.inlineValue = value;
        slot.current = std::move(value);
        slot.animating = false;
    }

    void GuiObject::clearInlineStyle(const StyleProp prop) {
        StyleSlot &slot = styleSlot(prop);
        slot.inlineValue = std::monostate{};
        slot.current = std::monostate{};
        slot.animating = false;
    }

    ScreenGui *GuiObject::screenGui() const noexcept {
        for (Instance *ancestor = parent(); ancestor != nullptr; ancestor = ancestor->parent())
            if (auto *screen = dynamic_cast<ScreenGui *>(ancestor))
                return screen;
        return nullptr;
    }

    UIListLayout *GuiObject::listLayout() const { return firstChildOf<UIListLayout>(*this); }
    UIGridLayout *GuiObject::gridLayout() const { return firstChildOf<UIGridLayout>(*this); }
    UIPadding *GuiObject::padding() const { return firstChildOf<UIPadding>(*this); }
    UICorner *GuiObject::corner() const { return firstChildOf<UICorner>(*this); }
    UIStroke *GuiObject::stroke() const { return firstChildOf<UIStroke>(*this); }
    UIAspectRatioConstraint *GuiObject::aspectRatio() const { return firstChildOf<UIAspectRatioConstraint>(*this); }
    UISizeConstraint *GuiObject::sizeConstraint() const { return firstChildOf<UISizeConstraint>(*this); }

    ScreenGui::ScreenGui(std::string name) : Instance{{}, InstanceType::Nothing, std::move(name)} {}
}
