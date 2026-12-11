#include "engine/input/window_input_device.hxx"

#include <optional>

#include "input/window_mkb_input.hxx"

namespace york::input {
    namespace {
        std::optional<GamepadButton> gamepadButtonForKey(const KeyCode code) noexcept {
            switch (code) {
            case KeyCode::ButtonA: return GamepadButton::A;
            case KeyCode::ButtonB: return GamepadButton::B;
            case KeyCode::ButtonX: return GamepadButton::X;
            case KeyCode::ButtonY: return GamepadButton::Y;
            case KeyCode::ButtonL1: return GamepadButton::LeftBumper;
            case KeyCode::ButtonR1: return GamepadButton::RightBumper;
            case KeyCode::ButtonL2: return GamepadButton::LeftTrigger;
            case KeyCode::ButtonR2: return GamepadButton::RightTrigger;
            case KeyCode::ButtonLeftStick: return GamepadButton::LeftThumb;
            case KeyCode::ButtonRightStick: return GamepadButton::RightThumb;
            case KeyCode::ButtonStart: return GamepadButton::Start;
            case KeyCode::ButtonSelect: return GamepadButton::Back;
            case KeyCode::ButtonDpadUp: return GamepadButton::DpadUp;
            case KeyCode::ButtonDpadDown: return GamepadButton::DpadDown;
            case KeyCode::ButtonDpadLeft: return GamepadButton::DpadLeft;
            case KeyCode::ButtonDpadRight: return GamepadButton::DpadRight;
            default: return std::nullopt;
            }
        }
    }

    bool WindowInputDevice::isKeyDown(const KeyCode key) const {
        if (const auto button = gamepadButtonForKey(key))
            return gamepad_.isButtonDown(*button);
        if (isMouseKeyCode(key))
            return !mouseSuspended_ && !pointerSunk_ && keyboardMouse_.isMouseButtonDown(glfwMouseButton(key));
        const int native = glfwKey(key);
        return !keyboardSuspended_ && native >= 0 && keyboardMouse_.isKeyDown(native);
    }

    bool WindowInputDevice::wasKeyPressed(const KeyCode key) const {
        if (const auto button = gamepadButtonForKey(key))
            return gamepad_.wasButtonPressed(*button);
        if (isMouseKeyCode(key))
            return !mouseSuspended_ && !pointerSunk_ &&
                   keyboardMouse_.wasMouseButtonPressed(glfwMouseButton(key));
        const int native = glfwKey(key);
        return !keyboardSuspended_ && native >= 0 && keyboardMouse_.wasKeyPressed(native);
    }

    float WindowInputDevice::gamepadAxis(const GamepadAxis axis) const {
        return gamepad_.axis(axis);
    }

    glm::vec2 WindowInputDevice::consumeMouseDelta() {
        const glm::vec2 delta = keyboardMouse_.consumeMouseDelta();
        return mouseSuspended_ ? glm::vec2{0.0f} : delta;
    }

    glm::vec2 WindowInputDevice::consumeScrollDelta() {
        const glm::vec2 delta = keyboardMouse_.consumeScrollDelta();
        if (mouseSuspended_)
            return glm::vec2{0.0f};
        if (pointerSunk_) {
            uiScroll_ += delta;
            return glm::vec2{0.0f};
        }
        return delta;
    }

    glm::vec2 WindowInputDevice::takeUiScroll() {
        glm::vec2 scroll = uiScroll_;
        uiScroll_ = {};
        if (pointerSunk_ && !mouseSuspended_)
            scroll += keyboardMouse_.consumeScrollDelta();
        return scroll;
    }

    glm::vec2 WindowInputDevice::mousePosition() const {
        return keyboardMouse_.getMousePosition();
    }

    bool WindowInputDevice::isMouseCaptured() const {
        return keyboardMouse_.isMouseLocked();
    }

    void WindowInputDevice::setMouseCaptured(const bool captured) {
        keyboardMouse_.setMouseLocked(captured);
    }

    MouseBehavior WindowInputDevice::mouseBehavior() const {
        if (keyboardMouse_.isMouseLocked())
            return MouseBehavior::LockCenter;
        if (keyboardMouse_.isMouseLockedInPlace())
            return MouseBehavior::LockCurrentPosition;
        return MouseBehavior::Default;
    }

    void WindowInputDevice::setMouseBehavior(const MouseBehavior behavior) {
        switch (behavior) {
        case MouseBehavior::Default: keyboardMouse_.setMouseLocked(false); break;
        case MouseBehavior::LockCenter: keyboardMouse_.setMouseLocked(true); break;
        case MouseBehavior::LockCurrentPosition: keyboardMouse_.setMouseLockedInPlace(true); break;
        }
    }
}
