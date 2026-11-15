#include "input/gamepad_input.hxx"

#include <algorithm>
#include <vector>

namespace york::input {
    namespace {
        // Main-thread registry mirroring WindowMkbInput's instance table.
        std::vector<GamepadInput *> gamepadInstances_{};
    }

    GamepadInput::GamepadInput() {
        gamepadInstances_.push_back(this);
    }

    GamepadInput::~GamepadInput() {
        std::erase(gamepadInstances_, this);
    }

    void GamepadInput::beginFrame() {
        pressed_.fill(false);
    }

    void GamepadInput::poll() {
        std::array<bool, buttonCount> current{};
        std::array<float, axisCount> axes{};
        bool connected = false;
        bool axesRead = false;
        for (int pad = 0; pad < padCount; ++pad) {
            const int joystick = GLFW_JOYSTICK_1 + pad;
            if (glfwJoystickIsGamepad(joystick) == 0)
                continue;
            GLFWgamepadstate state{};
            if (glfwGetGamepadState(joystick, &state) == 0)
                continue;
            connected = true;
            for (int button = 0; button <= GLFW_GAMEPAD_BUTTON_DPAD_RIGHT; ++button)
                current[button] = current[button] || state.buttons[button] == GLFW_PRESS;
            // GLFW reports triggers as axes while the script API treats them as
            // buttons, so a half pull is the digital press threshold.
            current[static_cast<int>(GamepadButton::LeftTrigger)] =
                current[static_cast<int>(GamepadButton::LeftTrigger)] ||
                state.axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER] >= 0.5f;
            current[static_cast<int>(GamepadButton::RightTrigger)] =
                current[static_cast<int>(GamepadButton::RightTrigger)] ||
                state.axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] >= 0.5f;
            if (!axesRead) {
                for (int axis = 0; axis < axisCount; ++axis)
                    axes[axis] = state.axes[axis];
                axesRead = true;
            }
        }
        for (int button = 0; button < buttonCount; ++button) {
            pressed_[button] = current[button] && !previous_[button];
            previous_[button] = current[button];
        }
        down_ = current;
        axes_ = axes;
        connected_ = connected;
    }

    void beginGamepadInputFrame() {
        for (GamepadInput *gamepad : gamepadInstances_)
            gamepad->beginFrame();
    }

    void pollGamepads() {
        for (GamepadInput *gamepad : gamepadInstances_)
            gamepad->poll();
    }
}
