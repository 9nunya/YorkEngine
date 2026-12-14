#ifndef YORK_ENGINE_GUI_OBJECT_HXX
#define YORK_ENGINE_GUI_OBJECT_HXX

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <glm/glm.hpp>

#include "engine/core/instance.hxx"
#include "engine/input/key_code.hxx"
#include "engine/ui/text_layout.hxx"
#include "engine/ui/ui_types.hxx"

namespace york::engine {
    // ---- styling slots -------------------------------------------------------

    // The properties a StyleSheet can set. Each GuiObject keeps, per property,
    // the value set directly on the Instance (inline, always wins), the value
    // the cascade picked (target) and the value being drawn (current), which
    // trails the target while a transition runs.
    enum class StyleProp : std::uint8_t {
        BackgroundColor3,
        BackgroundTransparency,
        TextColor3,
        TextTransparency,
        Font,
        TextSize,
        CornerRadius,
        BorderColor3,
        BorderSizePixel,
        BorderTransparency,
        PaddingLeft,
        PaddingRight,
        PaddingTop,
        PaddingBottom,
        ImageColor3,
        ImageTransparency,
        Opacity,
        Transition,
        Count,
    };
    inline constexpr std::size_t kStylePropCount = static_cast<std::size_t>(StyleProp::Count);

    enum class StyleKind : std::uint8_t { Number, Color, String, UDim };
    using StyleValue = std::variant<std::monostate, double, glm::vec3, std::string, ui::UDim>;

    struct StylePropInfo {
        StyleProp prop;
        // The Luau / reflection property name.
        std::string_view name;
        // The stylesheet declaration name.
        std::string_view css;
        StyleKind kind;
        // Text properties inherit down the tree when nothing sets them.
        bool inherited;
        StyleValue initial;
    };

    [[nodiscard]] const StylePropInfo &stylePropInfo(StyleProp prop);
    // By stylesheet name ("font-size") or property name ("TextSize").
    [[nodiscard]] std::optional<StyleProp> findStyleProp(std::string_view name);

    struct StyleSlot {
        StyleValue inlineValue;
        StyleValue target;
        StyleValue current;
        StyleValue from;
        double elapsed{};
        double duration{};
        bool animating{};
    };

    // ---- input -----------------------------------------------------------------

    struct GuiInput {
        enum class Type : std::uint8_t { MouseButton1, MouseButton2, MouseButton3, MouseMovement, MouseWheel, Keyboard };
        Type type{Type::MouseMovement};
        input::KeyCode key{input::KeyCode::Unknown};
        glm::vec2 position{};
        // MouseWheel only: +1 per notch away from the user.
        float wheel{};
    };

    // ---- layout results ----------------------------------------------------------

    // Everything the layout pass produced for one object, in surface pixels.
    struct GuiLayout {
        glm::vec2 position{};
        glm::vec2 size{};
        // Region this object may draw into (ancestors' clipping).
        ui::Rect clip;
        // Size of the scrollable area (ScrollingFrame).
        glm::vec2 canvas{};
        ui::TextLayout text;
        float textSize{};
        bool placed{};
    };

    class UIListLayout;
    class UIGridLayout;
    class UIPadding;
    class UICorner;
    class UIStroke;
    class UIAspectRatioConstraint;
    class UISizeConstraint;
    class ScreenGui;

    // Roblox-style 2D element. Every kind of element is one class with a
    // `Kind`; the subclasses below only fix defaults. Position, Size and
    // AnchorPoint use UDim2/Vector2, a parent's rectangle is the reference
    // for scale, and the layout pass fills AbsolutePosition/AbsoluteSize.
    class GuiObject : public Instance {
    public:
        enum class Kind : std::uint8_t {
            Frame,
            TextLabel,
            TextButton,
            TextBox,
            ImageLabel,
            ImageButton,
            ScrollingFrame,
        };

        ~GuiObject() override;

        [[nodiscard]] Kind kind() const noexcept { return kind_; }
        [[nodiscard]] bool isButton() const noexcept { return kind_ == Kind::TextButton || kind_ == Kind::ImageButton; }
        [[nodiscard]] bool hasText() const noexcept {
            return kind_ == Kind::TextLabel || kind_ == Kind::TextButton || kind_ == Kind::TextBox;
        }
        [[nodiscard]] bool hasImage() const noexcept {
            return kind_ == Kind::ImageLabel || kind_ == Kind::ImageButton;
        }
        [[nodiscard]] bool isScrolling() const noexcept { return kind_ == Kind::ScrollingFrame; }

        // ---- layout -----------------------------------------------------------
        [[nodiscard]] ui::UDim2 position() const noexcept { return position_; }
        [[nodiscard]] ui::UDim2 size() const noexcept { return size_; }
        [[nodiscard]] glm::vec2 anchorPoint() const noexcept { return anchorPoint_; }
        [[nodiscard]] bool visible() const noexcept { return visible_; }
        [[nodiscard]] int zIndex() const noexcept { return zIndex_; }
        [[nodiscard]] int layoutOrder() const noexcept { return layoutOrder_; }
        [[nodiscard]] bool clipsDescendants() const noexcept { return clipsDescendants_; }
        [[nodiscard]] ui::AutomaticSize automaticSize() const noexcept { return automaticSize_; }
        // Active objects take part in hit testing and so receive pointer
        // events and hide the pointer from the game.
        [[nodiscard]] bool active() const noexcept { return active_; }
        // A disabled object (false) gets no events and matches `:disabled`.
        [[nodiscard]] bool interactable() const noexcept { return interactable_; }
        // Space-separated class names selectable as `.name` in a StyleSheet.
        [[nodiscard]] const std::string &classNames() const noexcept { return classNames_; }
        [[nodiscard]] bool hasClass(std::string_view name) const;

        void setPosition(ui::UDim2 value);
        void setSize(ui::UDim2 value);
        void setAnchorPoint(glm::vec2 value);
        void setVisible(bool value) noexcept { visible_ = value; }
        void setZIndex(int value) noexcept { zIndex_ = value; }
        // Degrees clockwise about the object's centre. It turns what this object draws, not its
        // children, its layout or its hit area.
        [[nodiscard]] float rotation() const noexcept { return rotation_; }
        void setRotation(float value) noexcept { rotation_ = value; }
        void setLayoutOrder(int value) noexcept { layoutOrder_ = value; }
        void setClipsDescendants(bool value) noexcept { clipsDescendants_ = value; }
        void setAutomaticSize(ui::AutomaticSize value) noexcept { automaticSize_ = value; }
        void setActive(bool value) noexcept { active_ = value; }
        void setInteractable(bool value) noexcept { interactable_ = value; }
        void setClassNames(std::string value) { classNames_ = std::move(value); }

        // Filled by the layout pass; they trail property changes by one update.
        [[nodiscard]] glm::vec2 absolutePosition() const noexcept { return layout_.position; }
        [[nodiscard]] glm::vec2 absoluteSize() const noexcept { return layout_.size; }
        [[nodiscard]] ui::Rect absoluteRect() const noexcept {
            return ui::Rect::fromPositionSize(layout_.position, layout_.size);
        }
        [[nodiscard]] glm::vec2 textBounds() const noexcept { return layout_.text.bounds; }
        [[nodiscard]] glm::vec2 absoluteCanvasSize() const noexcept { return layout_.canvas; }
        [[nodiscard]] GuiLayout &layoutState() noexcept { return layout_; }
        [[nodiscard]] const GuiLayout &layoutState() const noexcept { return layout_; }

        // ---- text ---------------------------------------------------------------
        [[nodiscard]] const std::string &text() const noexcept { return text_; }
        [[nodiscard]] bool textWrapped() const noexcept { return textWrapped_; }
        [[nodiscard]] bool textScaled() const noexcept { return textScaled_; }
        [[nodiscard]] ui::TextTruncate textTruncate() const noexcept { return textTruncate_; }
        [[nodiscard]] ui::TextXAlignment textXAlignment() const noexcept { return textXAlignment_; }
        [[nodiscard]] ui::TextYAlignment textYAlignment() const noexcept { return textYAlignment_; }
        [[nodiscard]] const std::string &placeholderText() const noexcept { return placeholderText_; }
        [[nodiscard]] bool clearTextOnFocus() const noexcept { return clearTextOnFocus_; }

        void setText(std::string value);
        void setTextWrapped(bool value) noexcept { textWrapped_ = value; }
        void setTextScaled(bool value) noexcept { textScaled_ = value; }
        void setTextTruncate(ui::TextTruncate value) noexcept { textTruncate_ = value; }
        void setTextXAlignment(ui::TextXAlignment value) noexcept { textXAlignment_ = value; }
        void setTextYAlignment(ui::TextYAlignment value) noexcept { textYAlignment_ = value; }
        void setPlaceholderText(std::string value) { placeholderText_ = std::move(value); }
        void setClearTextOnFocus(bool value) noexcept { clearTextOnFocus_ = value; }

        // ---- image ----------------------------------------------------------------
        // A project asset id; empty draws no image.
        [[nodiscard]] const std::string &image() const noexcept { return image_; }
        [[nodiscard]] ui::ScaleType scaleType() const noexcept { return scaleType_; }
        // Slice insets of the source image in its own pixels: left, top, right, bottom.
        [[nodiscard]] glm::vec4 sliceInsets() const noexcept { return sliceInsets_; }

        void setImage(std::string value) { image_ = std::move(value); }
        void setScaleType(ui::ScaleType value) noexcept { scaleType_ = value; }
        void setSliceInsets(glm::vec4 value);

        // ---- scrolling ------------------------------------------------------------
        [[nodiscard]] ui::UDim2 canvasSize() const noexcept { return canvasSize_; }
        [[nodiscard]] glm::vec2 canvasPosition() const noexcept { return canvasPosition_; }
        [[nodiscard]] float scrollBarThickness() const noexcept { return scrollBarThickness_; }
        [[nodiscard]] bool scrollingEnabled() const noexcept { return scrollingEnabled_; }
        [[nodiscard]] ui::AutomaticSize automaticCanvasSize() const noexcept { return automaticCanvasSize_; }
        // Largest valid CanvasPosition after the last layout pass.
        [[nodiscard]] glm::vec2 maxCanvasPosition() const noexcept;

        void setCanvasSize(ui::UDim2 value);
        // Clamped to the scrollable range once the layout knows it.
        void setCanvasPosition(glm::vec2 value);
        void setScrollBarThickness(float value);
        void setScrollingEnabled(bool value) noexcept { scrollingEnabled_ = value; }
        void setAutomaticCanvasSize(ui::AutomaticSize value) noexcept { automaticCanvasSize_ = value; }

        // ---- styling --------------------------------------------------------------
        // The value drawn right now: inline, else the cascade (animated), else
        // the inherited or initial value.
        [[nodiscard]] const StyleValue &styleValue(StyleProp prop) const;
        // What the property is when nothing sets it (differs by Kind).
        [[nodiscard]] const StyleValue &initialStyle(StyleProp prop) const;
        [[nodiscard]] double styleNumber(StyleProp prop) const;
        [[nodiscard]] glm::vec3 styleColor(StyleProp prop) const;
        [[nodiscard]] const std::string &styleString(StyleProp prop) const;
        [[nodiscard]] ui::UDim styleUDim(StyleProp prop) const;
        [[nodiscard]] bool hasInlineStyle(StyleProp prop) const noexcept;
        // Throws std::invalid_argument for a value of the wrong kind.
        void setInlineStyle(StyleProp prop, StyleValue value);
        void clearInlineStyle(StyleProp prop);
        [[nodiscard]] StyleSlot &styleSlot(StyleProp prop) noexcept { return style_[static_cast<std::size_t>(prop)]; }
        [[nodiscard]] const StyleSlot &styleSlot(StyleProp prop) const noexcept {
            return style_[static_cast<std::size_t>(prop)];
        }

        [[nodiscard]] glm::vec3 backgroundColor3() const { return styleColor(StyleProp::BackgroundColor3); }
        [[nodiscard]] float backgroundTransparency() const {
            return static_cast<float>(styleNumber(StyleProp::BackgroundTransparency));
        }
        [[nodiscard]] glm::vec3 textColor3() const { return styleColor(StyleProp::TextColor3); }
        [[nodiscard]] float textTransparency() const {
            return static_cast<float>(styleNumber(StyleProp::TextTransparency));
        }
        [[nodiscard]] const std::string &font() const { return styleString(StyleProp::Font); }
        [[nodiscard]] float textSize() const { return static_cast<float>(styleNumber(StyleProp::TextSize)); }
        [[nodiscard]] float opacity() const { return static_cast<float>(styleNumber(StyleProp::Opacity)); }

        // Pseudo-class state, set by the UiService from pointer and focus.
        [[nodiscard]] bool hovered() const noexcept { return hovered_; }
        [[nodiscard]] bool pressed() const noexcept { return pressed_; }
        [[nodiscard]] bool focused() const noexcept { return focused_; }
        void setHovered(bool value) noexcept { hovered_ = value; }
        void setPressed(bool value) noexcept { pressed_ = value; }
        void setFocused(bool value) noexcept { focused_ = value; }

        // Caret position of a focused TextBox, in codepoints.
        [[nodiscard]] std::size_t caret() const noexcept { return caret_; }
        void setCaret(std::size_t value) noexcept { caret_ = value; }

        // The ScreenGui this object lives under, or null.
        [[nodiscard]] ScreenGui *screenGui() const noexcept;

        // Modifier children (the first of each kind wins).
        [[nodiscard]] UIListLayout *listLayout() const;
        [[nodiscard]] UIGridLayout *gridLayout() const;
        [[nodiscard]] UIPadding *padding() const;
        [[nodiscard]] UICorner *corner() const;
        [[nodiscard]] UIStroke *stroke() const;
        [[nodiscard]] UIAspectRatioConstraint *aspectRatio() const;
        [[nodiscard]] UISizeConstraint *sizeConstraint() const;

        // ---- events ---------------------------------------------------------------
        // Pointer events carry the pointer position in surface pixels.
        Event<float, float> MouseEnter;
        Event<float, float> MouseLeave;
        Event<float, float> MouseMoved;
        Event<float, float> MouseButton1Down;
        Event<float, float> MouseButton1Up;
        Event<float, float> MouseButton2Down;
        Event<float, float> MouseButton2Up;
        // A press and release on the same object.
        Event<> MouseButton1Click;
        Event<> MouseButton2Click;
        // Buttons only: a left click, or Enter/Space while the button has focus.
        Event<> Activated;
        Event<GuiInput> InputBegan;
        Event<GuiInput> InputChanged;
        Event<GuiInput> InputEnded;
        // TextBox.
        Event<> Focused;
        Event<bool> FocusLost;
        Event<> TextChanged;

    protected:
        GuiObject(Kind kind, std::string name);

    private:
        Kind kind_;
        ui::UDim2 position_{};
        ui::UDim2 size_{{0.0f, 100.0f}, {0.0f, 100.0f}};
        glm::vec2 anchorPoint_{};
        bool visible_{true};
        int zIndex_{1};
        float rotation_{};
        int layoutOrder_{};
        bool clipsDescendants_{};
        ui::AutomaticSize automaticSize_{ui::AutomaticSize::None};
        bool active_{};
        bool interactable_{true};
        std::string classNames_;

        std::string text_;
        bool textWrapped_{};
        bool textScaled_{};
        ui::TextTruncate textTruncate_{ui::TextTruncate::None};
        ui::TextXAlignment textXAlignment_{ui::TextXAlignment::Center};
        ui::TextYAlignment textYAlignment_{ui::TextYAlignment::Center};
        std::string placeholderText_;
        bool clearTextOnFocus_{true};

        std::string image_;
        ui::ScaleType scaleType_{ui::ScaleType::Stretch};
        glm::vec4 sliceInsets_{};

        ui::UDim2 canvasSize_{{0.0f, 0.0f}, {2.0f, 0.0f}};
        glm::vec2 canvasPosition_{};
        float scrollBarThickness_{8.0f};
        bool scrollingEnabled_{true};
        ui::AutomaticSize automaticCanvasSize_{ui::AutomaticSize::None};

        std::array<StyleSlot, kStylePropCount> style_;
        bool hovered_{};
        bool pressed_{};
        bool focused_{};
        std::size_t caret_{};
        GuiLayout layout_;
    };

    class Frame final : public GuiObject {
    public:
        explicit Frame(std::string name = "Frame") : GuiObject{Kind::Frame, std::move(name)} {}
    };

    class TextLabel final : public GuiObject {
    public:
        explicit TextLabel(std::string name = "TextLabel") : GuiObject{Kind::TextLabel, std::move(name)} {}
    };

    class TextButton final : public GuiObject {
    public:
        explicit TextButton(std::string name = "TextButton") : GuiObject{Kind::TextButton, std::move(name)} {}
    };

    class TextBox final : public GuiObject {
    public:
        explicit TextBox(std::string name = "TextBox") : GuiObject{Kind::TextBox, std::move(name)} {}
    };

    class ImageLabel final : public GuiObject {
    public:
        explicit ImageLabel(std::string name = "ImageLabel") : GuiObject{Kind::ImageLabel, std::move(name)} {}
    };

    class ImageButton final : public GuiObject {
    public:
        explicit ImageButton(std::string name = "ImageButton") : GuiObject{Kind::ImageButton, std::move(name)} {}
    };

    class ScrollingFrame final : public GuiObject {
    public:
        explicit ScrollingFrame(std::string name = "ScrollingFrame")
            : GuiObject{Kind::ScrollingFrame, std::move(name)} {}
    };

    // Root of one UI tree. It fills the game surface; GuiObjects below it are
    // laid out against that rectangle. Place a ScreenGui anywhere under World.
    class ScreenGui final : public Instance {
    public:
        explicit ScreenGui(std::string name = "ScreenGui");

        [[nodiscard]] bool enabled() const noexcept { return enabled_; }
        [[nodiscard]] int displayOrder() const noexcept { return displayOrder_; }
        void setEnabled(bool value) noexcept { enabled_ = value; }
        void setDisplayOrder(int value) noexcept { displayOrder_ = value; }
        // False keeps this screen through a scene change, so a loading screen can cover one.
        [[nodiscard]] bool resetOnLoad() const noexcept { return resetOnLoad_; }
        void setResetOnLoad(bool value) noexcept { resetOnLoad_ = value; }

    private:
        bool resetOnLoad_{true};
        bool enabled_{true};
        int displayOrder_{};
    };

    // ---- layout and appearance modifiers -----------------------------------------
    // Children of a GuiObject (or ScreenGui) that change how it, or its
    // children, are laid out and drawn.

    // Stacks the siblings of this object's children along one axis.
    class UIListLayout final : public Instance {
    public:
        explicit UIListLayout(std::string name = "UIListLayout") : Instance{{}, InstanceType::Nothing, std::move(name)} {}

        ui::FillDirection fillDirection{ui::FillDirection::Vertical};
        ui::HorizontalAlignment horizontalAlignment{ui::HorizontalAlignment::Left};
        ui::VerticalAlignment verticalAlignment{ui::VerticalAlignment::Top};
        ui::SortOrder sortOrder{ui::SortOrder::LayoutOrder};
        ui::UDim padding{};
    };

    // Places children in a grid of equal cells.
    class UIGridLayout final : public Instance {
    public:
        explicit UIGridLayout(std::string name = "UIGridLayout") : Instance{{}, InstanceType::Nothing, std::move(name)} {}

        ui::UDim2 cellSize{{0.0f, 100.0f}, {0.0f, 100.0f}};
        ui::UDim2 cellPadding{{0.0f, 5.0f}, {0.0f, 5.0f}};
        ui::FillDirection fillDirection{ui::FillDirection::Horizontal};
        ui::HorizontalAlignment horizontalAlignment{ui::HorizontalAlignment::Left};
        ui::VerticalAlignment verticalAlignment{ui::VerticalAlignment::Top};
        ui::SortOrder sortOrder{ui::SortOrder::LayoutOrder};
    };

    // Insets the area the object's children are laid out in.
    class UIPadding final : public Instance {
    public:
        explicit UIPadding(std::string name = "UIPadding") : Instance{{}, InstanceType::Nothing, std::move(name)} {}

        ui::UDim left;
        ui::UDim right;
        ui::UDim top;
        ui::UDim bottom;
    };

    // Rounds the corners of the parent's background; scale is a fraction of
    // the parent's shorter side.
    class UICorner final : public Instance {
    public:
        explicit UICorner(std::string name = "UICorner") : Instance{{}, InstanceType::Nothing, std::move(name)} {}

        ui::UDim cornerRadius{0.0f, 8.0f};
    };

    // Draws a border inside the parent's outline.
    class UIStroke final : public Instance {
    public:
        explicit UIStroke(std::string name = "UIStroke") : Instance{{}, InstanceType::Nothing, std::move(name)} {}

        bool enabled{true};
        float thickness{1.0f};
        glm::vec3 color{0.0f};
        float transparency{};
    };

    class UIAspectRatioConstraint final : public Instance {
    public:
        explicit UIAspectRatioConstraint(std::string name = "UIAspectRatioConstraint")
            : Instance{{}, InstanceType::Nothing, std::move(name)} {}

        float aspectRatio{1.0f};
        ui::AspectType aspectType{ui::AspectType::FitWithinMaxSize};
        ui::DominantAxis dominantAxis{ui::DominantAxis::Width};
    };

    // Clamps the parent's size in pixels; a zero max means no maximum.
    class UISizeConstraint final : public Instance {
    public:
        explicit UISizeConstraint(std::string name = "UISizeConstraint")
            : Instance{{}, InstanceType::Nothing, std::move(name)} {}

        glm::vec2 minSize{0.0f};
        glm::vec2 maxSize{0.0f};
    };
}

#endif // YORK_ENGINE_GUI_OBJECT_HXX
