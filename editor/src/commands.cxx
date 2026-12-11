#include "editor/commands.hxx"

#include <algorithm>

namespace york::editor {
    std::string chordText(const ImGuiKeyChord chord) {
        if ((chord & ~ImGuiMod_Mask_) == ImGuiKey_None)
            return {};
        std::string text;
#if defined(__APPLE__)
        // ImGui maps ImGuiMod_Ctrl to Cmd on macOS.
        if (chord & ImGuiMod_Ctrl) text += "\xE2\x8C\x98"; // ⌘
        if (chord & ImGuiMod_Shift) text += "\xE2\x87\xA7"; // ⇧
        if (chord & ImGuiMod_Alt) text += "\xE2\x8C\xA5"; // ⌥
#else
        if (chord & ImGuiMod_Ctrl) text += "Ctrl+";
        if (chord & ImGuiMod_Shift) text += "Shift+";
        if (chord & ImGuiMod_Alt) text += "Alt+";
#endif
        text += ImGui::GetKeyName(static_cast<ImGuiKey>(chord & ~ImGuiMod_Mask_));
        return text;
    }

    void CommandRegistry::add(Command command) {
        commands_.push_back(std::move(command));
    }

    const Command *CommandRegistry::find(const std::string_view id) const {
        const auto found = std::find_if(commands_.begin(), commands_.end(),
                                        [&](const Command &command) { return command.id == id; });
        return found != commands_.end() ? &*found : nullptr;
    }

    bool CommandRegistry::isEnabled(const std::string_view id) const {
        const Command *command = find(id);
        return command != nullptr && (!command->enabled || command->enabled());
    }

    bool CommandRegistry::isChecked(const std::string_view id) const {
        const Command *command = find(id);
        return command != nullptr && command->checked && command->checked();
    }

    bool CommandRegistry::run(const std::string_view id) const {
        const Command *command = find(id);
        if (command == nullptr || !command->run || (command->enabled && !command->enabled()))
            return false;
        command->run();
        return true;
    }

    std::string CommandRegistry::shortcutText(const std::string_view id) const {
        const Command *command = find(id);
        return command != nullptr ? chordText(command->chord) : std::string{};
    }

    void CommandRegistry::processShortcuts(const bool allowPlainKeys) const {
        const bool typing = ImGui::GetIO().WantTextInput || !allowPlainKeys;
        for (const Command &command : commands_) {
            const auto key = static_cast<ImGuiKey>(command.chord & ~ImGuiMod_Mask_);
            if (key == ImGuiKey_None)
                continue;
            const bool functionKey = key >= ImGuiKey_F1 && key <= ImGuiKey_F12;
            if (typing && !(command.chord & ImGuiMod_Ctrl) && !functionKey)
                continue;
            if (ImGui::IsKeyChordPressed(command.chord) && (!command.enabled || command.enabled())) {
                command.run();
                return; // one command per key press
            }
        }
    }

    void CommandRegistry::menuItem(const std::string_view id) const {
        const Command *command = find(id);
        if (command == nullptr)
            return;
        const std::string shortcut = chordText(command->chord);
        const bool enabled = !command->enabled || command->enabled();
        const bool checked = command->checked && command->checked();
        if (ImGui::MenuItem(command->label.c_str(), shortcut.empty() ? nullptr : shortcut.c_str(), checked, enabled))
            command->run();
        if (!command->description.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
            ImGui::SetTooltip("%s", command->description.c_str());
    }
}
