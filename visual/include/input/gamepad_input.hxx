#ifndef YORK_GAMEPAD_INPUT_HXX
#define YORK_GAMEPAD_INPUT_HXX

#include <array>

#include "GLFW/glfw3.h"

namespace york::input {
    // Generic axes exposed by GLFW's standard gamepad mapping. Xbox, PlayStation,
    // and Switch controllers all report the same physical axis positions.
    enum class GamepadAxis : unsigned char {
        LeftX,
        LeftY,
        RightX,
        RightY,
        LeftTrigger,
        RightTrigger,
    };

    // The buttons follow GLFW's standard mapping, which is the generalized
    // console layout: Xbox A, PlayStation Cross, and Switch B are all ButtonA.
    // Trigger pulls become digital buttons so they can share the key API.
    enum class GamepadButton : unsigned char {
        A,
        B,
        X,
        Y,
        LeftBumper,
        RightBumper,
        Back,
        Start,
        Guide,
        LeftThumb,
        RightThumb,
        DpadUp,
        DpadDown,
        DpadLeft,
        DpadRight,
        LeftTrigger,
        RightTrigger,
    };

    // Per-frame gamepad state fed by GamepadInput::poll. Press edges remain
    // visible until the next platform::Window::pollEvents() boundary, matching
    // WindowMkbInput. Multiple connected pads are OR-ed together so a game can
    // use any controller without knowing which slot it occupies.
    class GamepadInput {
    public:
        static constexpr int padCount = 4;
        static constexpr int buttonCount = 17;
        static constexpr int axisCount = 6;

        GamepadInput();
        ~GamepadInput();

        GamepadInput(const GamepadInput &) = delete;
        GamepadInput &operator=(const GamepadInput &) = delete;

        [[nodiscard]] bool isConnected() const noexcept
            { return connected_; }
        [[nodiscard]] bool isButtonDown(const GamepadButton button) const
            { return down_[static_cast<int>(button)]; }
        [[nodiscard]] bool wasButtonPressed(const GamepadButton button) const
            { return pressed_[static_cast<int>(button)]; }
        [[nodiscard]] float axis(const GamepadAxis value) const
            { return axes_[static_cast<int>(value)]; }

    private:
        friend void beginGamepadInputFrame();
        friend void pollGamepads();

        void beginFrame();
        void poll();

        bool connected_{};
        std::array<bool, buttonCount> down_{};
        std::array<bool, buttonCount> previous_{};
        std::array<bool, buttonCount> pressed_{};
        std::array<float, axisCount> axes_{};
    };

    // Clears per-frame press edges of all live gamepads.
    void beginGamepadInputFrame();
    // Reads every registered gamepad after GLFW events have been pumped.
    void pollGamepads();
}

#endif // YORK_GAMEPAD_INPUT_HXX
