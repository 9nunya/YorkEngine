#ifndef YORK_ENGINE_WINDOW_INPUT_DEVICE_HXX
#define YORK_ENGINE_WINDOW_INPUT_DEVICE_HXX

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

    private:
        WindowMkbInput &keyboardMouse_;
        GamepadInput &gamepad_;
    };
}

#endif // YORK_ENGINE_WINDOW_INPUT_DEVICE_HXX
