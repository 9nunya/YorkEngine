#include "engine/input/key_code.hxx"

#include <array>

namespace york::input {
    namespace {
        constexpr auto entries = std::to_array<KeyCodeInfo>({
            { KeyCode::A, "A" }, { KeyCode::B, "B" }, { KeyCode::C, "C" },
            { KeyCode::D, "D" }, { KeyCode::E, "E" }, { KeyCode::F, "F" },
            { KeyCode::G, "G" }, { KeyCode::H, "H" }, { KeyCode::I, "I" },
            { KeyCode::J, "J" }, { KeyCode::K, "K" }, { KeyCode::L, "L" },
            { KeyCode::M, "M" }, { KeyCode::N, "N" }, { KeyCode::O, "O" },
            { KeyCode::P, "P" }, { KeyCode::Q, "Q" }, { KeyCode::R, "R" },
            { KeyCode::S, "S" }, { KeyCode::T, "T" }, { KeyCode::U, "U" },
            { KeyCode::V, "V" }, { KeyCode::W, "W" }, { KeyCode::X, "X" },
            { KeyCode::Y, "Y" }, { KeyCode::Z, "Z" },

            { KeyCode::Zero, "Zero" }, { KeyCode::One, "One" },
            { KeyCode::Two, "Two" }, { KeyCode::Three, "Three" },
            { KeyCode::Four, "Four" }, { KeyCode::Five, "Five" },
            { KeyCode::Six, "Six" }, { KeyCode::Seven, "Seven" },
            { KeyCode::Eight, "Eight" }, { KeyCode::Nine, "Nine" },

            { KeyCode::Space, "Space" },
            { KeyCode::Quote, "Quote" },
            { KeyCode::Comma, "Comma" },
            { KeyCode::Minus, "Minus" },
            { KeyCode::Period, "Period" },
            { KeyCode::Slash, "Slash" },
            { KeyCode::Semicolon, "Semicolon" },
            { KeyCode::Equals, "Equals" },
            { KeyCode::LeftBracket, "LeftBracket" },
            { KeyCode::BackSlash, "BackSlash" },
            { KeyCode::RightBracket, "RightBracket" },
            { KeyCode::GraveAccent, "GraveAccent" },

            { KeyCode::Escape, "Escape" },
            { KeyCode::Return, "Return" },
            { KeyCode::Backspace, "Backspace" },
            { KeyCode::Tab, "Tab" },
            { KeyCode::CapsLock, "CapsLock" },

            { KeyCode::LeftShift, "LeftShift" },
            { KeyCode::LeftControl, "LeftControl" },
            { KeyCode::LeftAlt, "LeftAlt" },
            { KeyCode::LeftMeta, "LeftMeta" },
            { KeyCode::RightShift, "RightShift" },
            { KeyCode::RightControl, "RightControl" },
            { KeyCode::RightAlt, "RightAlt" },
            { KeyCode::RightMeta, "RightMeta" },
            { KeyCode::Menu, "Menu" },

            { KeyCode::Insert, "Insert" },
            { KeyCode::Home, "Home" },
            { KeyCode::PageUp, "PageUp" },
            { KeyCode::Delete, "Delete" },
            { KeyCode::End, "End" },
            { KeyCode::PageDown, "PageDown" },
            { KeyCode::Right, "Right" },
            { KeyCode::Left, "Left" },
            { KeyCode::Down, "Down" },
            { KeyCode::Up, "Up" },

            { KeyCode::NumLock, "NumLock" },
            { KeyCode::ScrollLock, "ScrollLock" },
            { KeyCode::PrintScreen, "PrintScreen" },
            { KeyCode::Pause, "Pause" },

            { KeyCode::F1, "F1" }, { KeyCode::F2, "F2" }, { KeyCode::F3, "F3" },
            { KeyCode::F4, "F4" }, { KeyCode::F5, "F5" }, { KeyCode::F6, "F6" },
            { KeyCode::F7, "F7" }, { KeyCode::F8, "F8" }, { KeyCode::F9, "F9" },
            { KeyCode::F10, "F10" }, { KeyCode::F11, "F11" }, { KeyCode::F12, "F12" },

            { KeyCode::Keypad0, "Keypad0" }, { KeyCode::Keypad1, "Keypad1" },
            { KeyCode::Keypad2, "Keypad2" }, { KeyCode::Keypad3, "Keypad3" },
            { KeyCode::Keypad4, "Keypad4" }, { KeyCode::Keypad5, "Keypad5" },
            { KeyCode::Keypad6, "Keypad6" }, { KeyCode::Keypad7, "Keypad7" },
            { KeyCode::Keypad8, "Keypad8" }, { KeyCode::Keypad9, "Keypad9" },
            { KeyCode::KeypadDivide, "KeypadDivide" },
            { KeyCode::KeypadMultiply, "KeypadMultiply" },
            { KeyCode::KeypadMinus, "KeypadMinus" },
            { KeyCode::KeypadPlus, "KeypadPlus" },
            { KeyCode::KeypadEnter, "KeypadEnter" },
            { KeyCode::KeypadPeriod, "KeypadPeriod" },
            { KeyCode::KeypadEquals, "KeypadEquals" },

            { KeyCode::ButtonA, "ButtonA" },
            { KeyCode::ButtonB, "ButtonB" },
            { KeyCode::ButtonX, "ButtonX" },
            { KeyCode::ButtonY, "ButtonY" },
            { KeyCode::ButtonL1, "ButtonL1" },
            { KeyCode::ButtonR1, "ButtonR1" },
            { KeyCode::ButtonL2, "ButtonL2" },
            { KeyCode::ButtonR2, "ButtonR2" },
            { KeyCode::ButtonLeftStick, "ButtonLeftStick" },
            { KeyCode::ButtonRightStick, "ButtonRightStick" },
            { KeyCode::ButtonStart, "ButtonStart" },
            { KeyCode::ButtonSelect, "ButtonSelect" },
            { KeyCode::ButtonDpadUp, "ButtonDpadUp" },
            { KeyCode::ButtonDpadDown, "ButtonDpadDown" },
            { KeyCode::ButtonDpadLeft, "ButtonDpadLeft" },
            { KeyCode::ButtonDpadRight, "ButtonDpadRight" },

            { KeyCode::MouseButton1, "MouseButton1" },
            { KeyCode::MouseButton2, "MouseButton2" },
            { KeyCode::MouseButton3, "MouseButton3" },
            { KeyCode::MouseButton4, "MouseButton4" },
            { KeyCode::MouseButton5, "MouseButton5" },
        });
    }

    std::span<const KeyCodeInfo> keyCodeInfos() noexcept {
        return entries;
    }

    const char *keyCodeName(const KeyCode code) noexcept {
        for (const KeyCodeInfo &entry : entries)
            if (entry.code == code) return entry.name;
        return "Unknown";
    }

    std::optional<KeyCode> keyCodeFromName(const std::string_view name) noexcept {
        for (const KeyCodeInfo &entry : entries)
            if (name == entry.name) return entry.code;
        return std::nullopt;
    }
}
