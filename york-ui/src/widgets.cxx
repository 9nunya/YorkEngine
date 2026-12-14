#include "ui/widgets.hxx"

#include <algorithm>
#include <cctype>
#include <cmath>

#include <imgui_internal.h>

namespace york::ui {
    namespace {
        // Maps the 24-unit design grid onto the icon's screen box.
        struct Pen {
            ImDrawList *list;
            ImVec2 origin;
            float scale;
            ImU32 color;
            float thickness;

            [[nodiscard]] ImVec2 at(const float x, const float y) const {
                return {origin.x + x * scale, origin.y + y * scale};
            }
            void line(const float x0, const float y0, const float x1, const float y1) const {
                list->AddLine(at(x0, y0), at(x1, y1), color, thickness);
            }
            void rect(const float x0, const float y0, const float x1, const float y1) const {
                list->AddRect(at(x0, y0), at(x1, y1), color, 0.0f, thickness);
            }
            void fillRect(const float x0, const float y0, const float x1, const float y1) const {
                list->AddRectFilled(at(x0, y0), at(x1, y1), color);
            }
            void circle(const float x, const float y, const float r) const {
                list->AddCircle(at(x, y), r * scale, color, 0, thickness);
            }
            void dot(const float x, const float y, const float r) const {
                list->AddCircleFilled(at(x, y), r * scale, color);
            }
            void poly(std::initializer_list<ImVec2> points, const bool closed) const {
                ImVec2 mapped[16];
                int count = 0;
                for (const ImVec2 &p : points)
                    mapped[count++] = at(p.x, p.y);
                list->AddPolyline(mapped, count, color, thickness, closed ? ImDrawFlags_Closed : ImDrawFlags_None);
            }
            void fillPoly(std::initializer_list<ImVec2> points) const {
                ImVec2 mapped[16];
                int count = 0;
                for (const ImVec2 &p : points)
                    mapped[count++] = at(p.x, p.y);
                list->AddConvexPolyFilled(mapped, count, color);
            }
            void arc(const float x, const float y, const float r, const float from, const float to) const {
                list->PathArcTo(at(x, y), r * scale, from, to, 20);
                list->PathStroke(color, thickness);
            }
        };

        void cube(const Pen &p) {
            p.poly({{12, 3}, {20, 7.5f}, {20, 16.5f}, {12, 21}, {4, 16.5f}, {4, 7.5f}}, true);
            p.line(12, 12, 20, 7.5f);
            p.line(12, 12, 12, 21);
            p.line(12, 12, 4, 7.5f);
        }

        void arrowHead(const Pen &p, const float x, const float y, const float dx, const float dy) {
            // Two short strokes back from the tip, perpendicular-ish.
            p.line(x, y, x - dx * 3 - dy * 3, y - dy * 3 + dx * 3);
            p.line(x, y, x - dx * 3 + dy * 3, y - dy * 3 - dx * 3);
        }
    }

    void drawIcon(ImDrawList *drawList, const Icon icon, const ImVec2 topLeft, const float size, const ImU32 color) {
        const Pen p{drawList, topLeft, size / 24.0f, color, std::max(1.0f, size / 16.0f)};
        constexpr float pi = 3.14159265f;
        switch (icon) {
            case Icon::Save:
                p.poly({{5, 4}, {16, 4}, {19, 7}, {19, 20}, {5, 20}}, true);
                p.rect(8, 4, 15, 9);
                p.rect(8, 14, 16, 20);
                break;
            case Icon::Undo:
                p.arc(13, 14, 6, -pi * 0.5f, pi * 0.5f);
                p.line(13, 8, 6, 8);
                arrowHead(p, 6, 8, -1, 0);
                break;
            case Icon::Redo:
                p.arc(11, 14, 6, pi * 0.5f, pi * 1.5f);
                p.line(11, 8, 18, 8);
                arrowHead(p, 18, 8, 1, 0);
                break;
            case Icon::Duplicate:
                p.rect(8, 8, 19, 19);
                p.poly({{5, 15}, {5, 5}, {15, 5}}, false);
                break;
            case Icon::Delete:
                p.line(5, 7, 19, 7);
                p.poly({{7, 7}, {8, 20}, {16, 20}, {17, 7}}, false);
                p.line(10, 4, 14, 4);
                p.line(10, 11, 10, 17);
                p.line(14, 11, 14, 17);
                break;
            case Icon::Select:
                p.poly({{6, 4}, {18, 11}, {12.5f, 12.5f}, {10, 18}}, true);
                break;
            case Icon::Move:
                p.line(12, 3, 12, 21);
                p.line(3, 12, 21, 12);
                arrowHead(p, 12, 3, 0, -1);
                arrowHead(p, 12, 21, 0, 1);
                arrowHead(p, 3, 12, -1, 0);
                arrowHead(p, 21, 12, 1, 0);
                break;
            case Icon::Rotate:
                p.arc(12, 12, 7, -pi * 0.25f, pi * 1.5f);
                p.line(17, 4, 17, 8);
                p.line(17, 8, 13, 8);
                break;
            case Icon::Scale:
                p.rect(4, 12, 12, 20);
                p.line(12, 12, 20, 4);
                p.poly({{14, 4}, {20, 4}, {20, 10}}, false);
                break;
            case Icon::Part:
            case Icon::MeshPart:
                cube(p);
                if (icon == Icon::MeshPart)
                    p.dot(12, 12, 1.5f);
                break;
            case Icon::Folder:
                p.poly({{3, 6}, {9, 6}, {11, 8}, {21, 8}, {21, 19}, {3, 19}}, true);
                break;
            case Icon::Model:
            case Icon::Group:
                p.rect(3, 3, 11, 11);
                p.rect(13, 13, 21, 21);
                p.poly({{11, 7}, {17, 7}, {17, 13}}, false);
                p.poly({{13, 17}, {7, 17}, {7, 11}}, false);
                break;
            case Icon::Anchor:
                p.circle(12, 5, 2);
                p.line(12, 7, 12, 21);
                p.line(8, 10, 16, 10);
                p.arc(12, 13, 7, pi * 0.15f, pi * 0.85f);
                break;
            case Icon::Align:
                p.line(4, 4, 4, 20);
                p.rect(8, 7, 18, 11);
                p.rect(8, 14, 14, 18);
                break;
            case Icon::Play:
                p.fillPoly({{7, 4}, {20, 12}, {7, 20}});
                break;
            case Icon::Run:
                p.circle(12, 12, 8);
                p.line(12, 12, 12, 6);
                p.line(12, 12, 16, 15);
                break;
            case Icon::Pause:
                p.fillRect(7, 5, 10, 19);
                p.fillRect(14, 5, 17, 19);
                break;
            case Icon::Stop:
                p.fillRect(6, 6, 18, 18);
                break;
            case Icon::Panel:
                p.rect(3, 4, 21, 20);
                p.line(15, 4, 15, 20);
                break;
            case Icon::Grid:
                p.rect(3, 3, 21, 21);
                p.line(9, 3, 9, 21);
                p.line(15, 3, 15, 21);
                p.line(3, 9, 21, 9);
                p.line(3, 15, 21, 15);
                break;
            case Icon::Wireframe:
                cube(p);
                p.line(4, 16.5f, 20, 7.5f);
                break;
            case Icon::Reset:
                p.arc(12, 12, 8, pi * 0.6f, pi * 2.3f);
                p.line(5, 9, 5, 14);
                p.line(5, 14, 10, 14);
                break;
            case Icon::Build:
                p.line(5, 19, 13, 11);
                p.poly({{13, 11}, {12, 6}, {16, 3}, {21, 8}, {18, 12}}, true);
                break;
            case Icon::File:
                p.poly({{6, 3}, {14, 3}, {19, 8}, {19, 21}, {6, 21}}, true);
                p.poly({{14, 3}, {14, 8}, {19, 8}}, false);
                break;
            case Icon::Script:
                p.poly({{6, 3}, {14, 3}, {19, 8}, {19, 21}, {6, 21}}, true);
                p.poly({{11, 11}, {9, 14}, {11, 17}}, false);
                p.poly({{14, 11}, {16, 14}, {14, 17}}, false);
                break;
            case Icon::Image:
                p.rect(3, 4, 21, 20);
                p.poly({{3, 17}, {9, 11}, {13, 15}, {16, 12}, {21, 17}}, false);
                p.circle(16, 8, 1.5f);
                break;
            case Icon::Light:
                p.circle(12, 10, 5);
                p.line(10, 16, 14, 16);
                p.line(10, 19, 14, 19);
                break;
            case Icon::Camera:
                p.rect(3, 7, 16, 18);
                p.poly({{16, 10}, {21, 7}, {21, 18}, {16, 15}}, true);
                break;
            case Icon::Attachment:
                p.circle(12, 12, 5);
                p.dot(12, 12, 1.5f);
                break;
            case Icon::Constraint:
                p.circle(6, 18, 2.5f);
                p.circle(18, 6, 2.5f);
                p.line(8, 16, 16, 8);
                break;
            case Icon::Droplet:
                // A drop: round below, drawn to a point above.
                p.arc(12, 14, 6, -pi * 0.2f, pi * 1.2f);
                p.line(16.85f, 10.47f, 12, 3);
                p.line(7.15f, 10.47f, 12, 3);
                break;
            case Icon::World:
                p.circle(12, 12, 8);
                p.line(4, 12, 20, 12);
                p.arc(12, 12, 8, -pi * 0.5f, pi * 0.5f);
                break;
            case Icon::Service:
                p.rect(4, 4, 20, 20);
                p.line(8, 9, 16, 9);
                p.line(8, 12, 16, 12);
                p.line(8, 15, 13, 15);
                break;
            case Icon::Plus:
                p.line(12, 5, 12, 19);
                p.line(5, 12, 19, 12);
                break;
            case Icon::Close:
                p.line(6, 6, 18, 18);
                p.line(18, 6, 6, 18);
                break;
            case Icon::Search:
                p.circle(10, 10, 6);
                p.line(14.5f, 14.5f, 20, 20);
                break;
            case Icon::Import:
                p.line(12, 3, 12, 15);
                arrowHead(p, 12, 15, 0, 1);
                p.poly({{4, 14}, {4, 20}, {20, 20}, {20, 14}}, false);
                break;
            case Icon::Info:
                p.circle(12, 12, 8);
                p.line(12, 11, 12, 17);
                p.dot(12, 7.5f, 1.2f);
                break;
            case Icon::Warning:
                p.poly({{12, 3}, {21, 20}, {3, 20}}, true);
                p.line(12, 9, 12, 14);
                p.dot(12, 17, 1.2f);
                break;
            case Icon::Error:
                p.circle(12, 12, 8);
                p.line(9, 9, 15, 15);
                p.line(15, 9, 9, 15);
                break;
            case Icon::Breakpoint:
                p.dot(12, 12, 6);
                break;
            case Icon::Continue:
                p.fillRect(5, 5, 8, 19);
                p.fillPoly({{11, 5}, {20, 12}, {11, 19}});
                break;
            case Icon::StepOver:
                p.arc(12, 13, 7, pi, pi * 2.0f);
                arrowHead(p, 19, 13, 0, 1);
                p.dot(12, 19, 1.5f);
                break;
            case Icon::StepInto:
                p.line(12, 3, 12, 15);
                arrowHead(p, 12, 15, 0, 1);
                p.dot(12, 20, 1.5f);
                break;
            case Icon::StepOut:
                p.line(12, 17, 12, 5);
                arrowHead(p, 12, 5, 0, -1);
                p.dot(12, 20, 1.5f);
                break;
        }
    }

    void icon(const Icon kind, const theme::Color color) {
        const float size = ImGui::GetFontSize();
        const ImVec2 position = ImGui::GetCursorScreenPos();
        drawIcon(ImGui::GetWindowDrawList(), kind, position, size, theme::u32(color));
        ImGui::Dummy({size, size});
    }

    void tooltip(const std::string_view title, const std::string_view body, const std::string_view shortcut) {
        if (!ImGui::BeginTooltip())
            return;
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 22.0f);
        ImGui::TextUnformatted(title.data(), title.data() + title.size());
        if (!body.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicDim));
            ImGui::TextUnformatted(body.data(), body.data() + body.size());
            ImGui::PopStyleColor();
        }
        if (!shortcut.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicFaint));
            ImGui::TextUnformatted(shortcut.data(), shortcut.data() + shortcut.size());
            ImGui::PopStyleColor();
        }
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }

    bool ribbonButton(const RibbonButton &button) {
        const float fontSize = ImGui::GetFontSize();
        const float iconSize = std::round(fontSize * 1.6f);
        const ImVec2 labelSize = ImGui::CalcTextSize(button.label);
        const ImVec2 padding{6.0f, 5.0f};
        const ImVec2 size{
            std::max(iconSize + padding.x * 2.0f, labelSize.x + padding.x * 2.0f),
            padding.y * 2.0f + iconSize + 4.0f + labelSize.y,
        };

        ImGui::PushID(button.id);
        ImGui::BeginDisabled(!button.enabled);
        const ImVec2 min = ImGui::GetCursorScreenPos();
        const ImVec2 max{min.x + size.x, min.y + size.y};
        const bool clicked = ImGui::InvisibleButton("##button", size);
        const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
        ImDrawList *list = ImGui::GetWindowDrawList();

        if (button.pressed) {
            list->AddRectFilled(min, max, theme::u32(theme::kAccentWash), 2.0f);
            list->AddRect(min, max, theme::u32(theme::withAlpha(theme::kAccent, 0.45f)), 2.0f);
        } else if (hovered && button.enabled) {
            list->AddRectFilled(min, max, theme::u32(theme::kSteel3), 2.0f);
            // The sheen sweep: a soft band crosses the button once, ~0.45s,
            // timed from when the hover started.
            const float hoverTime = ImGui::GetCurrentContext()->HoveredIdTimer;
            if (hoverTime < 0.45f) {
                const float t = hoverTime / 0.45f;
                const float bandX = min.x - size.x * 0.4f + (size.x * 1.8f) * t;
                const ImU32 clear = theme::u32(theme::withAlpha(theme::kCeramic, 0.0f));
                const ImU32 bright = theme::u32(theme::withAlpha(theme::kCeramic, 0.08f));
                list->PushClipRect(min, max, true);
                list->AddRectFilledMultiColor({bandX - size.x * 0.2f, min.y}, {bandX, max.y}, clear, bright, bright, clear);
                list->AddRectFilledMultiColor({bandX, min.y}, {bandX + size.x * 0.2f, max.y}, bright, clear, clear, bright);
                list->PopClipRect();
            }
        }

        const theme::Color tint = button.pressed ? theme::kAccent : button.iconColor;
        drawIcon(list, button.icon, {min.x + (size.x - iconSize) * 0.5f, min.y + padding.y}, iconSize,
                 theme::u32(button.enabled ? tint : theme::withAlpha(tint, 0.35f)));
        list->AddText({min.x + (size.x - labelSize.x) * 0.5f, min.y + padding.y + iconSize + 4.0f},
                      theme::u32(button.pressed ? theme::kAccent
                                 : button.enabled ? theme::kCeramic : theme::kCeramicFaint),
                      button.label);
        ImGui::EndDisabled();
        if (hovered && ImGui::GetCurrentContext()->HoveredIdTimer > 0.35f)
            tooltip(button.tooltipTitle, button.tooltipBody, button.shortcut);
        ImGui::PopID();
        return clicked && button.enabled;
    }

    void sheenLine(ImDrawList *drawList, const ImVec2 left, const float width) {
        const ImU32 clear = theme::u32(theme::withAlpha(theme::kCeramic, 0.0f));
        const ImU32 mid = theme::u32(theme::withAlpha(theme::kCeramic, 0.14f));
        const ImU32 peak = theme::u32(theme::withAlpha(theme::kCeramic, 0.26f));
        const float x0 = left.x;
        const float x1 = left.x + width * 0.3f;
        const float x2 = left.x + width * 0.5f;
        const float x3 = left.x + width * 0.7f;
        const float x4 = left.x + width;
        const float y0 = left.y;
        const float y1 = left.y + 1.0f;
        drawList->AddRectFilledMultiColor({x0, y0}, {x1, y1}, clear, mid, mid, clear);
        drawList->AddRectFilledMultiColor({x1, y0}, {x2, y1}, mid, peak, peak, mid);
        drawList->AddRectFilledMultiColor({x2, y0}, {x3, y1}, peak, mid, mid, peak);
        drawList->AddRectFilledMultiColor({x3, y0}, {x4, y1}, mid, clear, clear, mid);
    }

    void brushedSteel(ImDrawList *drawList, const ImVec2 min, const ImVec2 max) {
        const ImU32 top = theme::u32(theme::hex(0x2C3036));
        const ImU32 bottom = theme::u32(theme::hex(0x22262A));
        drawList->AddRectFilledMultiColor(min, max, top, top, bottom, bottom);
        // Grain: a faint light line every 3px and a dark one between, kept
        // below 2% contrast so it reads as texture, never as stripes.
        const ImU32 light = theme::u32(theme::withAlpha(theme::kCeramic, 0.018f));
        const ImU32 dark = theme::u32(theme::withAlpha(theme::kGunmetal0, 0.06f));
        for (float x = std::floor(min.x); x < max.x; x += 3.0f) {
            drawList->AddLine({x, min.y}, {x, max.y}, light);
            drawList->AddLine({x + 1.5f, min.y}, {x + 1.5f, max.y}, dark);
        }
        sheenLine(drawList, min, max.x - min.x);
        drawList->AddLine({min.x, max.y - 1.0f}, {max.x, max.y - 1.0f}, theme::u32(theme::kSeam));
    }

    void sectionLabel(const std::string_view text) {
        std::string upper{text};
        std::transform(upper.begin(), upper.end(), upper.begin(),
                       [](const unsigned char c) { return static_cast<char>(std::toupper(c)); });
        ImGui::PushStyleColor(ImGuiCol_Text, theme::vec4(theme::kCeramicFaint));
        ImGui::TextUnformatted(upper.c_str());
        ImGui::PopStyleColor();
    }

    bool inputText(const char *label, std::string &text, const ImGuiInputTextFlags flags) {
        const auto resize = [](ImGuiInputTextCallbackData *data) -> int {
            if (data->EventFlag == ImGuiInputTextFlags_CallbackResize) {
                auto *string = static_cast<std::string *>(data->UserData);
                string->resize(static_cast<std::size_t>(data->BufTextLen));
                data->Buf = string->data();
            }
            return 0;
        };
        return ImGui::InputText(label, text.data(), text.capacity() + 1,
                                flags | ImGuiInputTextFlags_CallbackResize, resize, &text);
    }

    bool filterField(const char *id, std::string &text, const char *hint) {
        ImGui::SetNextItemWidth(-FLT_MIN);
        const auto resize = [](ImGuiInputTextCallbackData *data) -> int {
            if (data->EventFlag == ImGuiInputTextFlags_CallbackResize) {
                auto *string = static_cast<std::string *>(data->UserData);
                string->resize(static_cast<std::size_t>(data->BufTextLen));
                data->Buf = string->data();
            }
            return 0;
        };
        return ImGui::InputTextWithHint(id, hint, text.data(), text.capacity() + 1,
                                        ImGuiInputTextFlags_CallbackResize, resize, &text);
    }

    bool matchesFilter(const std::string_view text, const std::string_view filter) {
        if (filter.empty())
            return true;
        const auto lower = [](const unsigned char c) { return static_cast<char>(std::tolower(c)); };
        const auto found = std::search(text.begin(), text.end(), filter.begin(), filter.end(),
                                       [&](const char a, const char b) { return lower(a) == lower(b); });
        return found != text.end();
    }
}
