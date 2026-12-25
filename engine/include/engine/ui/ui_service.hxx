#ifndef YORK_ENGINE_UI_SERVICE_HXX
#define YORK_ENGINE_UI_SERVICE_HXX

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <glm/glm.hpp>

#include "engine/core/service.hxx"
#include "engine/input/key_code.hxx"
#include "engine/ui/glyph_atlas.hxx"
#include "engine/ui/gui_object.hxx"
#include "engine/ui/layout.hxx"
#include "engine/ui/ui_painter.hxx"
#include "types/texture_data.hxx"
#include "types/ui_draw.hxx"

namespace york::engine {
    class World;

    // One frame of pointer and keyboard state for the UI, in UI pixels (the
    // surface origin is its top-left corner). The Engine fills it from the
    // input device; tests fill it by hand.
    struct UiInputFrame {
        // False while the game owns the mouse (locked cursor) or no pointer is
        // available; the UI then neither hovers nor takes clicks.
        bool pointerPresent{};
        glm::vec2 pointer{};
        // Left, right, middle: held this frame.
        std::array<bool, 3> buttons{};
        // Wheel notches, +y away from the user.
        glm::vec2 scroll{};
        // Typed text and editing keys (press and repeat) for a focused TextBox.
        std::u32string text;
        std::vector<input::KeyCode> editKeys;
    };

    // Owns everything the in-game UI needs between frames: fonts, the glyph
    // atlas, images, hover/press/focus state, and the layout of every enabled
    // ScreenGui under the World. It never touches the GPU; buildDrawData()
    // hands the renderer plain data.
    class UiService final : public Service {
    public:
        // Returns the bytes of a project asset (font, image, stylesheet).
        using AssetBytes = std::function<std::optional<std::string>(std::string_view assetId)>;

        explicit UiService(World &world);
        ~UiService() override;

        [[nodiscard]] ui::FontLibrary &fonts() noexcept { return fonts_; }
        void setAssetProvider(AssetBytes provider);
        // Pictures decoded ahead (Engine::requestAsset): asked before the bytes are read and
        // decoded here. Hands over the only copy, or null.
        using DecodedImages = std::function<std::shared_ptr<types::ImageData>(std::string_view assetId)>;
        void setDecodedImages(DecodedImages provider) { decoded_ = std::move(provider); }
        // Whether a picture has been read already.
        [[nodiscard]] bool hasImage(const std::string_view assetId) const { return images_.contains(assetId); }
        // A tree of ScreenGuis the engine owns outside the World (the shell's own interfaces).
        // They draw above the game's and are not visible to scripts.
        void addExternalRoot(Instance &root);
        void removeExternalRoot(Instance &root);
        // Draws only the external roots and leaves the World alone. The boot pump uses it on
        // the main thread while the script thread is still building the game's UI.
        void setExternalOnly(const bool only) noexcept {
            externalOnly_.store(only, std::memory_order_release);
            layoutStale_ = true;
        }

        // Size of the drawing surface in UI pixels and the framebuffer pixels
        // per UI pixel (the display's content scale).
        void setSurface(glm::vec2 size, float contentScale);
        [[nodiscard]] glm::vec2 surfaceSize() const noexcept { return surfaceSize_; }
        [[nodiscard]] float contentScale() const noexcept { return contentScale_; }

        // Styles, lays out, then routes the input and fires events.
        void update(float deltaSeconds, const UiInputFrame &input);
        // Styles and lays out without input or time passing.
        void layout();

        // The topmost visible, active, interactable object at `point`.
        [[nodiscard]] GuiObject *hitTest(glm::vec2 point);
        // Editor selection uses paint order and clipping but does not require Active.
        [[nodiscard]] GuiObject *pickForEditing(glm::vec2 point);
        [[nodiscard]] bool isDrawnForEditing(const GuiObject &object);

        // ---- input sinking ---------------------------------------------------------
        // True while the pointer is over an active object. Game code should
        // ignore mouse buttons and the wheel then; InputService does so for
        // scripts that read input through it.
        [[nodiscard]] bool pointerOverUi() const noexcept { return hoverTarget_ != nullptr; }
        // Pointer over the UI, or a click that began on the UI is still held.
        [[nodiscard]] bool sinksPointer() const noexcept;
        // A TextBox has focus and takes typing.
        [[nodiscard]] bool capturesKeyboard() const noexcept { return focused_ != nullptr; }
        // Wheel movement the UI did not use and the game may.
        [[nodiscard]] glm::vec2 unusedScroll() const noexcept { return unusedScroll_; }

        [[nodiscard]] GuiObject *hoveredObject() const noexcept { return hoverTarget_; }
        [[nodiscard]] GuiObject *focusedTextBox() const noexcept { return focused_; }
        // Gives a TextBox the keyboard; releasing fires FocusLost(submitted).
        void focus(GuiObject &textBox);
        void release(GuiObject &textBox, bool submitted);

        // ---- drawing -------------------------------------------------------------------
        // Quads for every enabled ScreenGui (low DisplayOrder first), plus the
        // textures the renderer is missing. Valid until the next call.
        [[nodiscard]] const types::UiDrawData &buildDrawData();
        // The renderer consumed the last buildDrawData(): its uploads are done.
        void frameSubmitted();

    private:
        struct Screen {
            ScreenGui *gui{};
            std::vector<ui::DrawEntry> entries;
        };

        struct ImageSlot {
            std::uint32_t texture{};
            int width{};
            int height{};
            bool uploaded{};
            std::vector<std::uint8_t> pixels;
        };

        struct ScrollDrag {
            enum class Mode : std::uint8_t { Content, VerticalBar, HorizontalBar };
            GuiObject *frame{};
            Mode mode{Mode::Content};
            glm::vec2 startPointer{};
            glm::vec2 startCanvas{};
            float grab{};
            bool moved{};
        };

        void relayout(float deltaSeconds);
        void collectScreens();
        void loadStyleAssets(Screen &screen);
        [[nodiscard]] GuiObject *hitTestEntries(glm::vec2 point) const;
        [[nodiscard]] std::optional<ui::ImageInfo> imageFor(std::string_view assetId);

        void routePointer(const UiInputFrame &input);
        void press(std::size_t button, GuiObject *target, glm::vec2 pointer);
        void releaseButton(std::size_t button, GuiObject *target, glm::vec2 pointer);
        void updateHover(GuiObject *target, const UiInputFrame &input);
        void routeWheel(const UiInputFrame &input);
        void routeText(const UiInputFrame &input);
        void dragScroll(glm::vec2 pointer);
        [[nodiscard]] bool beginBarDrag(GuiObject &frame, glm::vec2 pointer);

        void watch(GuiObject &object);
        void forget(GuiObject *object);
        [[nodiscard]] bool live(const GuiObject *object) const noexcept {
            return object != nullptr && watches_.contains(const_cast<GuiObject *>(object));
        }
        template <typename EventType, typename... Args>
        void fire(GuiObject *object, EventType GuiObject::*member, Args... args) {
            if (live(object))
                (object->*member).fire(args...);
        }
        void setPressedChain(GuiObject &object, bool pressed);

        World &world_;
        ui::FontLibrary fonts_;
        ui::GlyphAtlas atlas_;
        AssetBytes assets_;
        DecodedImages decoded_;
        glm::vec2 surfaceSize_{};
        float contentScale_{1.0f};
        double time_{};

        std::vector<Screen> screens_;
        // Every ScreenGui in the World, in tree order, enabled or not. Kept
        // between frames: walking a big World (thousands of parts) with a
        // dynamic_cast per node every frame was a fixed per-frame cost.
        // Rebuilt only after a ScreenGui enters or leaves the World (a move
        // inside it fires both), which is all that can change this list.
        std::vector<ScreenGui *> worldScreens_;
        std::atomic<bool> worldScreensStale_{true};
        std::vector<Instance *> externalRoots_;
        Event<Instance *, Instance *>::Connection addedConnection_;
        Event<Instance *, Instance *>::Connection removingConnection_;
        std::atomic<bool> externalOnly_{false};
        std::atomic<bool> layoutStale_{true};

        std::unordered_map<GuiObject *, Event<Instance *>::Connection> watches_;
        std::vector<GuiObject *> hoverChain_;
        GuiObject *hoverTarget_{};
        GuiObject *focused_{};
        std::array<GuiObject *, 3> pressTarget_{};
        std::array<bool, 3> previousButtons_{};
        std::array<bool, 3> gameOwned_{};
        ScrollDrag drag_;
        glm::vec2 lastPointer_{};
        glm::vec2 unusedScroll_{};

        std::map<std::string, ImageSlot, std::less<>> images_;
        std::uint32_t nextImageTexture_{1};
        types::UiDrawData draw_;
        std::vector<std::uint64_t> builtAtlasVersions_;
        std::vector<std::uint64_t> submittedAtlasVersions_;
    };
}

#endif // YORK_ENGINE_UI_SERVICE_HXX
