#ifndef YORK_ENGINE_INPUT_DEVICE_HXX
#define YORK_ENGINE_INPUT_DEVICE_HXX

#include <glm/vec2.hpp>

#include "engine/input/key_code.hxx"
#include "input/gamepad_input.hxx"

namespace york::input {
    // How the mouse cursor behaves. Default shows a free cursor. LockCenter
    // hides it and delivers unbounded deltas (the capture behavior).
    // LockCurrentPosition does the same, but GetMousePosition stays at the
    // spot the cursor had when the lock began, and it reappears there.
    enum class MouseBehavior : unsigned char {
        Default,
        LockCenter,
        LockCurrentPosition,
    };

    // The raw state InputService needs. WindowInputDevice adapts the live GLFW
    // window and gamepads; tests and future device families can provide their
    // own implementation without creating a window.
    class InputDevice {
    public:
        virtual ~InputDevice() = default;

        [[nodiscard]] virtual bool isKeyDown(KeyCode key) const = 0;
        [[nodiscard]] virtual bool wasKeyPressed(KeyCode key) const = 0;
        [[nodiscard]] virtual float gamepadAxis(GamepadAxis axis) const = 0;

        [[nodiscard]] virtual glm::vec2 consumeMouseDelta() = 0;
        [[nodiscard]] virtual glm::vec2 consumeScrollDelta() = 0;
        [[nodiscard]] virtual glm::vec2 mousePosition() const = 0;
        [[nodiscard]] virtual bool isMouseCaptured() const = 0;
        virtual void setMouseCaptured(bool captured) = 0;
        // Shares state with setMouseCaptured: capture is LockCenter, and the
        // most recent call from either API wins.
        [[nodiscard]] virtual MouseBehavior mouseBehavior() const = 0;
        virtual void setMouseBehavior(MouseBehavior behavior) = 0;
    };
}

#endif // YORK_ENGINE_INPUT_DEVICE_HXX
