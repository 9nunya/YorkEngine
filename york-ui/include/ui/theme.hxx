#ifndef YORK_UI_THEME_HXX
#define YORK_UI_THEME_HXX

#include <imgui.h>

namespace york::ui::theme {
    // Design tokens (notes/yorkeditor-ui-design.md, D10). Defined once here and
    // consumed everywhere; values are sRGB as written in the design notes.
    struct Color {
        float r, g, b, a{1.0f};
    };

    [[nodiscard]] constexpr Color hex(const unsigned rgb, const float alpha = 1.0f) {
        return {
            static_cast<float>((rgb >> 16) & 0xFF) / 255.0f,
            static_cast<float>((rgb >> 8) & 0xFF) / 255.0f,
            static_cast<float>(rgb & 0xFF) / 255.0f,
            alpha,
        };
    }

    // Ground / fields
    inline constexpr Color kGunmetal0 = hex(0x121417);
    inline constexpr Color kGunmetal1 = hex(0x1A1D21);
    // Raised chrome
    inline constexpr Color kSteel2 = hex(0x262A2F);
    inline constexpr Color kSteel3 = hex(0x343940);
    inline constexpr Color kSeam = hex(0x3D434B);
    // Text
    inline constexpr Color kCeramic = hex(0xE4E2DC);
    inline constexpr Color kCeramicDim = hex(0x959BA3);
    inline constexpr Color kCeramicFaint = hex(0x646A72);
    // The one accent: selection, focus, active tab, pressed tool
    inline constexpr Color kAccent = hex(0x6B97C4);
    inline constexpr Color kAccentWash = hex(0x6B97C4, 0.16f);
    // Semantic, always paired with an icon or a word
    inline constexpr Color kError = hex(0xE5484D);
    inline constexpr Color kWarning = hex(0xE07020);
    inline constexpr Color kSuccess = hex(0x3FA45B);
    inline constexpr Color kInfo = hex(0x4A90D9);

    // Applies the tokens and the crisp 0-2px geometry to an ImGui style.
    // `linearTarget` is true when the window is an sRGB swapchain: ImGui's
    // vertex colours are then treated as linear by the blend unit and the
    // tokens have to be decoded first, or every surface comes out washed out.
    void apply(ImGuiStyle &style, bool linearTarget);

    // Token as an ImGui colour for the active target (decoded when apply()
    // was told the target is linear). Use these for every custom draw call;
    // a raw IM_COL32 skips the decode and comes out washed out.
    [[nodiscard]] ImVec4 vec4(Color color);
    [[nodiscard]] ImU32 u32(Color color);
    [[nodiscard]] constexpr Color withAlpha(Color color, const float alpha) {
        color.a = alpha;
        return color;
    }
}

#endif // YORK_UI_THEME_HXX
