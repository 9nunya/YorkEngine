#ifndef YORK_UI_LUAU_LANGUAGE_HXX
#define YORK_UI_LUAU_LANGUAGE_HXX

#include <TextEditor.h>

namespace york::ui {
    // Luau on top of the editor widget's Lua definition: the Luau-only
    // keywords (continue, type, export), the York globals, and `--[[ ]]`
    // comments the Lua tokenizer already handles.
    [[nodiscard]] const TextEditor::Language *luauLanguage();

    // Code palette built from the D10 tokens (graphite field, ceramic text,
    // steel-blue only for the cursor line and selection).
    [[nodiscard]] TextEditor::Palette codePalette();
}

#endif // YORK_UI_LUAU_LANGUAGE_HXX
