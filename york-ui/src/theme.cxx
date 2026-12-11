#include "ui/theme.hxx"

#include <cmath>

namespace york::ui::theme {
    namespace {
        [[nodiscard]] float decode(const float channel) {
            // sRGB transfer function, inverse.
            return channel <= 0.04045f
                ? channel / 12.92f
                : std::pow((channel + 0.055f) / 1.055f, 2.4f);
        }

        [[nodiscard]] ImVec4 toImGui(const Color color, const bool linearTarget) {
            if (!linearTarget)
                return {color.r, color.g, color.b, color.a};
            return {decode(color.r), decode(color.g), decode(color.b), color.a};
        }

        bool activeLinearTarget{};
    }

    ImVec4 vec4(const Color color) {
        return toImGui(color, activeLinearTarget);
    }

    ImU32 u32(const Color color) {
        return ImGui::ColorConvertFloat4ToU32(vec4(color));
    }

    void apply(ImGuiStyle &style, const bool linearTarget) {
        activeLinearTarget = linearTarget;
        style = ImGuiStyle{};

        // Geometry: 4px grid, hairline seams, nothing rounder than 2px.
        style.WindowPadding = {8.0f, 8.0f};
        style.FramePadding = {6.0f, 4.0f};
        style.CellPadding = {6.0f, 3.0f};
        style.ItemSpacing = {8.0f, 4.0f};
        style.ItemInnerSpacing = {4.0f, 4.0f};
        style.IndentSpacing = 16.0f;
        style.ScrollbarSize = 12.0f;
        style.GrabMinSize = 10.0f;
        style.WindowBorderSize = 1.0f;
        style.ChildBorderSize = 1.0f;
        style.PopupBorderSize = 1.0f;
        style.FrameBorderSize = 0.0f;
        style.TabBorderSize = 0.0f;
        style.TabBarOverlineSize = 2.0f;
        style.DockingSeparatorSize = 1.0f;
        style.WindowRounding = 2.0f;
        style.ChildRounding = 2.0f;
        style.FrameRounding = 2.0f;
        style.PopupRounding = 2.0f;
        style.ScrollbarRounding = 2.0f;
        style.GrabRounding = 2.0f;
        style.TabRounding = 2.0f;
        style.WindowMenuButtonPosition = ImGuiDir_None;

        auto set = [&](const ImGuiCol slot, const Color color) {
            style.Colors[slot] = toImGui(color, linearTarget);
        };

        set(ImGuiCol_Text, kCeramic);
        set(ImGuiCol_TextDisabled, kCeramicFaint);
        set(ImGuiCol_WindowBg, kGunmetal1);
        set(ImGuiCol_ChildBg, withAlpha(kGunmetal1, 0.0f));
        set(ImGuiCol_PopupBg, kGunmetal0);
        set(ImGuiCol_Border, kSeam);
        set(ImGuiCol_BorderShadow, withAlpha(kGunmetal0, 0.0f));

        set(ImGuiCol_FrameBg, kGunmetal0);
        set(ImGuiCol_FrameBgHovered, kSteel2);
        set(ImGuiCol_FrameBgActive, kSteel3);

        set(ImGuiCol_TitleBg, kSteel2);
        set(ImGuiCol_TitleBgActive, kSteel2);
        set(ImGuiCol_TitleBgCollapsed, kSteel2);
        set(ImGuiCol_MenuBarBg, kSteel2);

        set(ImGuiCol_ScrollbarBg, withAlpha(kGunmetal0, 0.0f));
        set(ImGuiCol_ScrollbarGrab, kSteel3);
        set(ImGuiCol_ScrollbarGrabHovered, kSeam);
        set(ImGuiCol_ScrollbarGrabActive, kCeramicFaint);

        set(ImGuiCol_CheckMark, kAccent);
        set(ImGuiCol_CheckboxSelectedBg, kAccentWash);
        set(ImGuiCol_SliderGrab, kCeramicDim);
        set(ImGuiCol_SliderGrabActive, kAccent);

        set(ImGuiCol_Button, kSteel2);
        set(ImGuiCol_ButtonHovered, kSteel3);
        set(ImGuiCol_ButtonActive, kAccentWash);

        // Header = selected rows in trees and lists.
        set(ImGuiCol_Header, kAccentWash);
        set(ImGuiCol_HeaderHovered, withAlpha(kCeramic, 0.035f));
        set(ImGuiCol_HeaderActive, withAlpha(kAccent, 0.24f));

        set(ImGuiCol_Separator, kSeam);
        set(ImGuiCol_SeparatorHovered, kAccent);
        set(ImGuiCol_SeparatorActive, kAccent);
        set(ImGuiCol_ResizeGrip, withAlpha(kSeam, 0.0f));
        set(ImGuiCol_ResizeGripHovered, kSeam);
        set(ImGuiCol_ResizeGripActive, kAccent);
        set(ImGuiCol_InputTextCursor, kCeramic);

        // Tabs: steel strip, the selected tab sits on the panel field with
        // the accent overline (the "active tab" use of the accent).
        set(ImGuiCol_Tab, kSteel2);
        set(ImGuiCol_TabHovered, kSteel3);
        set(ImGuiCol_TabSelected, kGunmetal1);
        set(ImGuiCol_TabSelectedOverline, kAccent);
        set(ImGuiCol_TabDimmed, kSteel2);
        set(ImGuiCol_TabDimmedSelected, kGunmetal1);
        set(ImGuiCol_TabDimmedSelectedOverline, withAlpha(kAccent, 0.0f));

        set(ImGuiCol_DockingPreview, withAlpha(kAccent, 0.35f));
        set(ImGuiCol_DockingEmptyBg, kGunmetal0);

        set(ImGuiCol_PlotLines, kCeramicDim);
        set(ImGuiCol_PlotLinesHovered, kAccent);
        set(ImGuiCol_PlotHistogram, kCeramicDim);
        set(ImGuiCol_PlotHistogramHovered, kAccent);

        set(ImGuiCol_TableHeaderBg, kGunmetal0);
        set(ImGuiCol_TableBorderStrong, kSeam);
        set(ImGuiCol_TableBorderLight, withAlpha(kSeam, 0.5f));
        set(ImGuiCol_TableRowBg, withAlpha(kGunmetal1, 0.0f));
        set(ImGuiCol_TableRowBgAlt, withAlpha(kCeramic, 0.02f));

        set(ImGuiCol_TextLink, kAccent);
        set(ImGuiCol_TextSelectedBg, withAlpha(kAccent, 0.30f));
        set(ImGuiCol_TreeLines, kSeam);
        set(ImGuiCol_DragDropTarget, kAccent);
        set(ImGuiCol_DragDropTargetBg, kAccentWash);
        set(ImGuiCol_UnsavedMarker, kCeramicDim);
        set(ImGuiCol_NavCursor, kAccent);
        set(ImGuiCol_NavWindowingHighlight, kAccent);
        set(ImGuiCol_NavWindowingDimBg, withAlpha(kGunmetal0, 0.6f));
        set(ImGuiCol_ModalWindowDimBg, withAlpha(kGunmetal0, 0.6f));
    }
}
