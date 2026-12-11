#include "ui/luau_language.hxx"

#include <initializer_list>

#include "ui/theme.hxx"

namespace york::ui {
    const TextEditor::Language *luauLanguage() {
        static const TextEditor::Language language = [] {
            TextEditor::Language luau = *TextEditor::Language::Lua();
            luau.name = "Luau";
            for (const char *keyword : {"continue", "type", "export", "typeof"})
                luau.keywords.insert(keyword);
            // Engine globals and the Luau standard library extras, coloured
            // as known identifiers rather than user variables.
            for (const char *identifier : {
                     "game", "workspace", "script", "Instance", "Vector3", "Quaternion", "PFrame",
                     "Color3", "Enum", "task", "buffer", "bit32", "utf8", "vector"})
                luau.identifiers.insert(identifier);
            return luau;
        }();
        return &language;
    }

    TextEditor::Palette codePalette() {
        using namespace theme;
        TextEditor::Palette palette = TextEditor::GetDarkPalette();
        const auto set = [&](const TextEditor::Color slot, const theme::Color color) {
            palette[static_cast<std::size_t>(slot)] = u32(color);
        };
        set(TextEditor::Color::text, kCeramic);
        set(TextEditor::Color::keyword, hex(0xA9B8CC));
        set(TextEditor::Color::declaration, hex(0xA9B8CC));
        set(TextEditor::Color::number, hex(0xD8B98A));
        set(TextEditor::Color::string, hex(0xB9C59A));
        set(TextEditor::Color::punctuation, kCeramicDim);
        set(TextEditor::Color::preprocessor, kCeramicDim);
        set(TextEditor::Color::identifier, kCeramic);
        set(TextEditor::Color::knownIdentifier, kAccent);
        set(TextEditor::Color::comment, kCeramicFaint);
        set(TextEditor::Color::background, kGunmetal0);
        set(TextEditor::Color::cursor, kCeramic);
        set(TextEditor::Color::selection, withAlpha(kAccent, 0.30f));
        set(TextEditor::Color::whitespace, withAlpha(kCeramicFaint, 0.5f));
        set(TextEditor::Color::matchingBracketBackground, withAlpha(kAccent, 0.18f));
        set(TextEditor::Color::matchingBracketActive, kAccent);
        set(TextEditor::Color::matchingBracketLevel1, kCeramicDim);
        set(TextEditor::Color::matchingBracketLevel2, hex(0xA9B8CC));
        set(TextEditor::Color::matchingBracketLevel3, hex(0xD8B98A));
        set(TextEditor::Color::matchingBracketError, kError);
        set(TextEditor::Color::lineNumber, kCeramicFaint);
        set(TextEditor::Color::currentLineNumber, kCeramic);
        return palette;
    }
}
