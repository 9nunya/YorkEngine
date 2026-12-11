#ifndef YORK_ENGINE_STYLE_SHEET_HXX
#define YORK_ENGINE_STYLE_SHEET_HXX

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "engine/core/instance.hxx"
#include "engine/ui/gui_object.hxx"

namespace york::engine::ui {
    // Root matches the ScreenGui itself (`:root`), where variables are usually declared.
    enum class Pseudo : std::uint8_t { Hover, Pressed, Focused, Disabled, Root };
    enum class Combinator : std::uint8_t { Descendant, Child };

    // `Type.class#id:state`, every part optional.
    struct SimpleSelector {
        // Empty (or "*") matches any type; a class name also matches by base
        // ("GuiObject", "GuiButton").
        std::string type;
        std::string id;
        std::vector<std::string> classes;
        std::vector<Pseudo> pseudos;
    };

    // CSS specificity, compared id count first, then classes and pseudo-classes,
    // then types.
    struct Specificity {
        int ids{};
        int classes{};
        int types{};
        friend auto operator<=>(const Specificity &, const Specificity &) = default;
    };

    // `parts[i]` and `parts[i + 1]` are joined by `combinators[i]`; the last
    // part is the subject.
    struct Selector {
        std::vector<SimpleSelector> parts;
        std::vector<Combinator> combinators;
        Specificity specificity;
    };

    // Parses "A > B.c:hover, #d". nullopt with `error` set for bad syntax.
    [[nodiscard]] std::optional<std::vector<Selector>> parseSelectorList(std::string_view text, std::string &error);
    // True if `subject` (a GuiObject or ScreenGui) matches, checking its
    // ancestors for combinators. State pseudo-classes read the GuiObject state.
    [[nodiscard]] bool selectorMatches(const Selector &selector, const Instance &subject);

    struct StyleDeclaration {
        StyleProp prop;
        StyleValue value;
    };

    // One CSS declaration, possibly a shorthand, as typed property values.
    // Empty with `error` set if the name or value is not understood.
    [[nodiscard]] std::vector<StyleDeclaration> parseDeclaration(std::string_view name, std::string_view value,
                                                                  std::string &error);
    // "12px", "50%", "calc(100% - 8px)" or a bare number of pixels.
    [[nodiscard]] std::optional<UDim> parseUDim(std::string_view text);

    struct StyleRule {
        std::vector<Selector> selectors;
        std::vector<StyleDeclaration> declarations;
    };

    // Resolves the cascade for every GuiObject below `screen` and advances
    // transitions by `deltaSeconds`. Inline values win, then the matching
    // rule with the highest specificity (later rules break ties), then the
    // parent's value for inherited text properties, then the initial value.
    void resolveStyles(ScreenGui &screen, double deltaSeconds);
}

namespace york::engine {
    // CSS-like rules for the GuiObjects below the sheet's parent (a ScreenGui
    // or any GuiObject). Rules come from `Source` text and from AddRule
    // calls; both kinds apply, text rules first.
    class StyleSheet final : public Instance {
    public:
        explicit StyleSheet(std::string name = "StyleSheet");

        // Replaces the text rules. Anything the parser could not understand
        // is skipped and listed in warnings().
        void setSource(std::string source);
        [[nodiscard]] const std::string &source() const noexcept { return source_; }

        // A project stylesheet asset id; the UiService loads its text into
        // Source the first time it sees the id.
        void setAsset(std::string asset);
        [[nodiscard]] const std::string &asset() const noexcept { return asset_; }
        [[nodiscard]] bool assetLoaded() const noexcept { return assetLoaded_; }
        void loadAsset(std::string text);

        // Throws std::invalid_argument for an unparsable selector.
        void addRule(std::string_view selector, std::vector<ui::StyleDeclaration> declarations);
        // `--name` variables used by `var(--name)` in text rules.
        void setVariable(std::string name, std::string value);
        void clearScriptRules() { scriptRules_.clear(); }

        [[nodiscard]] const std::vector<ui::StyleRule> &textRules() const noexcept { return textRules_; }
        [[nodiscard]] const std::vector<ui::StyleRule> &scriptRules() const noexcept { return scriptRules_; }
        [[nodiscard]] const std::vector<std::string> &warnings() const noexcept { return warnings_; }

    private:
        struct RawRule {
            std::string selector;
            std::vector<std::pair<std::string, std::string>> declarations;
        };

        void rebuild();

        std::string source_;
        std::string asset_;
        bool assetLoaded_{};
        std::vector<RawRule> rawRules_;
        std::map<std::string, std::string> variables_;
        std::vector<ui::StyleRule> textRules_;
        std::vector<ui::StyleRule> scriptRules_;
        std::vector<std::string> warnings_;
        // Warnings from reading the text, which a rebuild keeps.
        std::size_t sourceWarningCount_{};
    };
}

#endif // YORK_ENGINE_STYLE_SHEET_HXX
