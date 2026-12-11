#ifndef YORK_ENGINE_WINDOW_INPUT_DEVICE_HXX
#define YORK_ENGINE_WINDOW_INPUT_DEVICE_HXX

#include <glm/vec2.hpp>

#include "engine/input/input_device.hxx"

namespace york::input {
    class WindowMkbInput;
    class GamepadInput;

    // Bridges the host window's keyboard/mouse state and its gamepads into the
    // single KeyCode namespace exposed to scripts.
    class WindowInputDevice final : public InputDevice {
    public:
        WindowInputDevice(WindowMkbInput &keyboardMouse, GamepadInput &gamepad)
            : keyboardMouse_{keyboardMouse}, gamepad_{gamepad} {}

        [[nodiscard]] bool isKeyDown(KeyCode key) const override;
        [[nodiscard]] bool wasKeyPressed(KeyCode key) const override;
        [[nodiscard]] float gamepadAxis(GamepadAxis axis) const override;

        [[nodiscard]] glm::vec2 consumeMouseDelta() override;
        [[nodiscard]] glm::vec2 consumeScrollDelta() override;
        [[nodiscard]] glm::vec2 mousePosition() const override;
        [[nodiscard]] bool isMouseCaptured() const override;
        void setMouseCaptured(bool captured) override;
        [[nodiscard]] MouseBehavior mouseBehavior() const override;
        void setMouseBehavior(MouseBehavior behavior) override;

        // Host UI ownership (editor panels, D4): a suspended keyboard or mouse
        // reads as idle to the game. Mouse motion is still drained so it
        // does not arrive in one jump once the game gets the mouse back.
        void setSuspended(bool keyboard, bool mouse) noexcept {
            keyboardSuspended_ = keyboard;
            mouseSuspended_ = mouse;
        }
        [[nodiscard]] bool mouseSuspended() const noexcept { return mouseSuspended_; }

        // In-game UI ownership: while the UI sinks the pointer (it is over
        // the UI, or a click that began there is held) mouse buttons read as
        // up and the wheel as still to the game. The keyboard is untouched.
        // Wheel movement the game would have read is kept for the UI.
        void setPointerSunk(bool sunk) noexcept { pointerSunk_ = sunk; }
        // The wheel movement the UI gets this frame: what the game was denied
        // plus what is pending while the pointer is sunk.
        [[nodiscard]] glm::vec2 takeUiScroll();

    private:
        WindowMkbInput &keyboardMouse_;
        GamepadInput &gamepad_;
        bool keyboardSuspended_{};
        bool mouseSuspended_{};
        bool pointerSunk_{};
        glm::vec2 uiScroll_{};
    };
}

#endif // YORK_ENGINE_WINDOW_INPUT_DEVICE_HXX
