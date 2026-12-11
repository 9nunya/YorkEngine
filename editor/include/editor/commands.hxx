#ifndef YORK_EDITOR_COMMANDS_HXX
#define YORK_EDITOR_COMMANDS_HXX

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <imgui.h>

namespace york::editor {
    // Save / Play / Undo ... are commands, not button callbacks (D3): menu,
    // ribbon and keyboard all run the same entry, with one enable state.
    struct Command {
        std::string id;
        std::string label;
        // Tooltip body (D11: explanations live in tooltips).
        std::string description;
        ImGuiKeyChord chord{ImGuiKey_None};
        std::function<void()> run;
        std::function<bool()> enabled;
        // Toggle commands show as checked/pressed.
        std::function<bool()> checked;
    };

    class CommandRegistry {
    public:
        void add(Command command);
        [[nodiscard]] const Command *find(std::string_view id) const;
        [[nodiscard]] bool isEnabled(std::string_view id) const;
        [[nodiscard]] bool isChecked(std::string_view id) const;
        // Runs the command if it exists and is enabled.
        bool run(std::string_view id) const;
        // "⌘S" / "Ctrl+S" for menus and tooltips.
        [[nodiscard]] std::string shortcutText(std::string_view id) const;
        // Fires commands whose chord was pressed this frame. Plain keys
        // (1-4, Delete, F2) only fire when `allowPlainKeys`; while typing in
        // a text field or the code editor only Ctrl/Cmd and F-key chords do.
        void processShortcuts(bool allowPlainKeys) const;

        // ImGui::MenuItem wired to a command.
        void menuItem(std::string_view id) const;

    private:
        std::vector<Command> commands_;
    };

    [[nodiscard]] std::string chordText(ImGuiKeyChord chord);
}

#endif // YORK_EDITOR_COMMANDS_HXX
