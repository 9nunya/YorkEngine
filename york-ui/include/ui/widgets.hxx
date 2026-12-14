#ifndef YORK_UI_WIDGETS_HXX
#define YORK_UI_WIDGETS_HXX

#include <cstdint>
#include <string>
#include <string_view>

#include <imgui.h>

#include "ui/theme.hxx"

namespace york::ui {
    // One geometric monochrome line set (D10): drawn with the draw list on a
    // 24-unit grid, tinted at runtime, no icon font and no emoji.
    enum class Icon : std::uint8_t {
        Save, Undo, Redo, Duplicate, Delete,
        Select, Move, Rotate, Scale,
        Part, MeshPart, Folder, Model, Group, Anchor, Align,
        Play, Run, Pause, Stop,
        Panel, Grid, Wireframe, Reset, Build,
        File, Script, Image, Light, Camera, Attachment, Constraint, World, Service, Droplet,
        Plus, Close, Search, Import,
        Info, Warning, Error, Breakpoint, StepOver, StepInto, StepOut, Continue,
    };

    void drawIcon(ImDrawList *drawList, Icon icon, ImVec2 topLeft, float size, ImU32 color);
    // Inline icon in a text row, sized to the current font.
    void icon(Icon icon, theme::Color color = theme::kCeramicDim);

    // Explanations live in tooltips (D11): a bold title, a body line and the
    // shortcut in the monospace-dim style.
    void tooltip(std::string_view title, std::string_view body = {}, std::string_view shortcut = {});

    struct RibbonButton {
        const char *id;
        Icon icon;
        const char *label;
        const char *tooltipTitle;
        const char *tooltipBody{""};
        const char *shortcut{""};
        bool pressed{};
        bool enabled{true};
        // Semantic tint for test controls (Play green, Run info, Stop red).
        theme::Color iconColor{theme::kCeramic};
    };

    // Comfortable ribbon button (icon over a short label). Returns true when
    // clicked. Hovering sweeps a single sheen across it (D10 motion).
    bool ribbonButton(const RibbonButton &button);

    // Brushed-steel raised chrome: steel gradient, faint vertical grain and the
    // specular line along the top edge that catches the light.
    void brushedSteel(ImDrawList *drawList, ImVec2 min, ImVec2 max);
    void sheenLine(ImDrawList *drawList, ImVec2 left, float width);

    // Small dimmed uppercase section label used in panels.
    void sectionLabel(std::string_view text);

    // Filter box that fills the available width.
    bool filterField(const char *id, std::string &text, const char *hint);

    // Case-insensitive substring match for filter boxes.
    [[nodiscard]] bool matchesFilter(std::string_view text, std::string_view filter);

    // InputText over std::string.
    bool inputText(const char *label, std::string &text, ImGuiInputTextFlags flags = 0);
}

#endif // YORK_UI_WIDGETS_HXX
