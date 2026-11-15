#ifndef YORK_ENGINE_KEY_CODE_HXX
#define YORK_ENGINE_KEY_CODE_HXX

#include <optional>
#include <span>
#include <string_view>

#include "GLFW/glfw3.h"

namespace york::input {
    // Gamepad codes occupy their own range above every GLFW keyboard constant.
    inline constexpr int gamepadKeyCodeBase = 0x1000;
    // Mouse buttons sit in a range above the gamepad codes. MouseButtonN is
    // GLFW's Nth mouse button: 1 is left, 2 is right, 3 is middle.
    inline constexpr int mouseKeyCodeBase = 0x2000;

    // Stable input identifiers shared by the native action system and the Luau
    // Enum.KeyCode table. Names follow Roblox's KeyCode surface where possible,
    // and gamepad buttons use the generalized console layout.
    enum class KeyCode : int {
        Unknown = GLFW_KEY_UNKNOWN,

        A = GLFW_KEY_A,
        B = GLFW_KEY_B,
        C = GLFW_KEY_C,
        D = GLFW_KEY_D,
        E = GLFW_KEY_E,
        F = GLFW_KEY_F,
        G = GLFW_KEY_G,
        H = GLFW_KEY_H,
        I = GLFW_KEY_I,
        J = GLFW_KEY_J,
        K = GLFW_KEY_K,
        L = GLFW_KEY_L,
        M = GLFW_KEY_M,
        N = GLFW_KEY_N,
        O = GLFW_KEY_O,
        P = GLFW_KEY_P,
        Q = GLFW_KEY_Q,
        R = GLFW_KEY_R,
        S = GLFW_KEY_S,
        T = GLFW_KEY_T,
        U = GLFW_KEY_U,
        V = GLFW_KEY_V,
        W = GLFW_KEY_W,
        X = GLFW_KEY_X,
        Y = GLFW_KEY_Y,
        Z = GLFW_KEY_Z,

        Zero = GLFW_KEY_0,
        One = GLFW_KEY_1,
        Two = GLFW_KEY_2,
        Three = GLFW_KEY_3,
        Four = GLFW_KEY_4,
        Five = GLFW_KEY_5,
        Six = GLFW_KEY_6,
        Seven = GLFW_KEY_7,
        Eight = GLFW_KEY_8,
        Nine = GLFW_KEY_9,

        Space = GLFW_KEY_SPACE,
        Quote = GLFW_KEY_APOSTROPHE,
        Comma = GLFW_KEY_COMMA,
        Minus = GLFW_KEY_MINUS,
        Period = GLFW_KEY_PERIOD,
        Slash = GLFW_KEY_SLASH,
        Semicolon = GLFW_KEY_SEMICOLON,
        Equals = GLFW_KEY_EQUAL,
        LeftBracket = GLFW_KEY_LEFT_BRACKET,
        BackSlash = GLFW_KEY_BACKSLASH,
        RightBracket = GLFW_KEY_RIGHT_BRACKET,
        GraveAccent = GLFW_KEY_GRAVE_ACCENT,

        Escape = GLFW_KEY_ESCAPE,
        Return = GLFW_KEY_ENTER,
        Backspace = GLFW_KEY_BACKSPACE,
        Tab = GLFW_KEY_TAB,
        CapsLock = GLFW_KEY_CAPS_LOCK,

        LeftShift = GLFW_KEY_LEFT_SHIFT,
        LeftControl = GLFW_KEY_LEFT_CONTROL,
        LeftAlt = GLFW_KEY_LEFT_ALT,
        LeftMeta = GLFW_KEY_LEFT_SUPER,
        RightShift = GLFW_KEY_RIGHT_SHIFT,
        RightControl = GLFW_KEY_RIGHT_CONTROL,
        RightAlt = GLFW_KEY_RIGHT_ALT,
        RightMeta = GLFW_KEY_RIGHT_SUPER,
        Menu = GLFW_KEY_MENU,

        Insert = GLFW_KEY_INSERT,
        Home = GLFW_KEY_HOME,
        PageUp = GLFW_KEY_PAGE_UP,
        Delete = GLFW_KEY_DELETE,
        End = GLFW_KEY_END,
        PageDown = GLFW_KEY_PAGE_DOWN,
        Right = GLFW_KEY_RIGHT,
        Left = GLFW_KEY_LEFT,
        Down = GLFW_KEY_DOWN,
        Up = GLFW_KEY_UP,

        NumLock = GLFW_KEY_NUM_LOCK,
        ScrollLock = GLFW_KEY_SCROLL_LOCK,
        PrintScreen = GLFW_KEY_PRINT_SCREEN,
        Pause = GLFW_KEY_PAUSE,

        F1 = GLFW_KEY_F1,
        F2 = GLFW_KEY_F2,
        F3 = GLFW_KEY_F3,
        F4 = GLFW_KEY_F4,
        F5 = GLFW_KEY_F5,
        F6 = GLFW_KEY_F6,
        F7 = GLFW_KEY_F7,
        F8 = GLFW_KEY_F8,
        F9 = GLFW_KEY_F9,
        F10 = GLFW_KEY_F10,
        F11 = GLFW_KEY_F11,
        F12 = GLFW_KEY_F12,

        Keypad0 = GLFW_KEY_KP_0,
        Keypad1 = GLFW_KEY_KP_1,
        Keypad2 = GLFW_KEY_KP_2,
        Keypad3 = GLFW_KEY_KP_3,
        Keypad4 = GLFW_KEY_KP_4,
        Keypad5 = GLFW_KEY_KP_5,
        Keypad6 = GLFW_KEY_KP_6,
        Keypad7 = GLFW_KEY_KP_7,
        Keypad8 = GLFW_KEY_KP_8,
        Keypad9 = GLFW_KEY_KP_9,
        KeypadDivide = GLFW_KEY_KP_DIVIDE,
        KeypadMultiply = GLFW_KEY_KP_MULTIPLY,
        KeypadMinus = GLFW_KEY_KP_SUBTRACT,
        KeypadPlus = GLFW_KEY_KP_ADD,
        KeypadEnter = GLFW_KEY_KP_ENTER,
        KeypadPeriod = GLFW_KEY_KP_DECIMAL,
        KeypadEquals = GLFW_KEY_KP_EQUAL,

        ButtonA = gamepadKeyCodeBase,
        ButtonB,
        ButtonX,
        ButtonY,
        ButtonL1,
        ButtonR1,
        ButtonL2,
        ButtonR2,
        ButtonLeftStick,
        ButtonRightStick,
        ButtonStart,
        ButtonSelect,
        ButtonDpadUp,
        ButtonDpadDown,
        ButtonDpadLeft,
        ButtonDpadRight,

        MouseButton1 = mouseKeyCodeBase,
        MouseButton2,
        MouseButton3,
        MouseButton4,
        MouseButton5,
    };

    struct KeyCodeInfo {
        KeyCode code;
        const char *name;
    };

    // Every bindable code, in stable table order. Unknown is deliberately absent.
    [[nodiscard]] std::span<const KeyCodeInfo> keyCodeInfos() noexcept;
    [[nodiscard]] const char *keyCodeName(KeyCode code) noexcept;
    [[nodiscard]] std::optional<KeyCode> keyCodeFromName(std::string_view name) noexcept;

    [[nodiscard]] constexpr bool isGamepadKeyCode(const KeyCode code) noexcept {
        return static_cast<int>(code) >= gamepadKeyCodeBase &&
               static_cast<int>(code) < mouseKeyCodeBase;
    }

    [[nodiscard]] constexpr bool isMouseKeyCode(const KeyCode code) noexcept {
        return static_cast<int>(code) >= mouseKeyCodeBase;
    }

    // The GLFW keyboard constant, or -1 for gamepad, mouse, and unknown codes.
    [[nodiscard]] constexpr int glfwKey(const KeyCode code) noexcept {
        return isGamepadKeyCode(code) || isMouseKeyCode(code) ? -1 : static_cast<int>(code);
    }

    // The GLFW mouse button constant, or -1 for every non-mouse code.
    [[nodiscard]] constexpr int glfwMouseButton(const KeyCode code) noexcept {
        return isMouseKeyCode(code) ? static_cast<int>(code) - mouseKeyCodeBase : -1;
    }
}

#endif // YORK_ENGINE_KEY_CODE_HXX
