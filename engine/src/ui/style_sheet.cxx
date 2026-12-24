#include "engine/ui/style_sheet.hxx"
#include "util/parse_number.hxx"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <stdexcept>

namespace york::engine::ui {
    namespace {
        [[nodiscard]] bool isSpace(const char c) {
            return std::isspace(static_cast<unsigned char>(c)) != 0;
        }

        [[nodiscard]] bool isIdentifier(const char c) {
            return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-';
        }

        [[nodiscard]] std::string trimmed(std::string_view text) {
            while (!text.empty() && isSpace(text.front())) text.remove_prefix(1);
            while (!text.empty() && isSpace(text.back())) text.remove_suffix(1);
            return std::string{text};
        }

        [[nodiscard]] std::string lowered(const std::string_view text) {
            std::string result{text};
            for (char &c : result)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return result;
        }

        [[nodiscard]] std::string unquoted(const std::string_view text) {
            if (text.size() >= 2 && (text.front() == '"' || text.front() == '\'') && text.back() == text.front())
                return std::string{text.substr(1, text.size() - 2)};
            return std::string{text};
        }

        // Splits at `separator` outside quotes and parentheses.
        template <typename Separator>
        [[nodiscard]] std::vector<std::string> splitTopLevel(const std::string_view text, Separator isSeparator) {
            std::vector<std::string> parts;
            std::string current;
            int depth = 0;
            char quote = 0;
            for (const char c : text) {
                if (quote != 0) {
                    current += c;
                    if (c == quote) quote = 0;
                    continue;
                }
                if (c == '"' || c == '\'') {
                    quote = c;
                    current += c;
                } else if (c == '(') {
                    ++depth;
                    current += c;
                } else if (c == ')') {
                    --depth;
                    current += c;
                } else if (depth == 0 && isSeparator(c)) {
                    parts.push_back(std::move(current));
                    current.clear();
                } else {
                    current += c;
                }
            }
            parts.push_back(std::move(current));
            return parts;
        }

        [[nodiscard]] std::vector<std::string> wordsOf(const std::string_view text) {
            std::vector<std::string> words;
            for (std::string &part : splitTopLevel(text, isSpace)) {
                std::string word = trimmed(part);
                if (!word.empty()) words.push_back(std::move(word));
            }
            return words;
        }

        // "12px" -> 12, "50%" -> 0.5, "120ms" -> 0.12, "0.2s" -> 0.2, "3" -> 3.
        [[nodiscard]] std::optional<double> parseQuantity(const std::string_view text) {
            const std::string word = lowered(trimmed(text));
            if (word.empty()) return std::nullopt;
            double number{};
            const auto [stop, error] = util::parseNumber(word.data(), word.data() + word.size(), number);
            if (error != std::errc{} || !std::isfinite(number)) return std::nullopt;
            const std::string_view unit{stop, static_cast<std::size_t>(word.data() + word.size() - stop)};
            if (unit.empty() || unit == "px" || unit == "s") return number;
            if (unit == "%") return number / 100.0;
            if (unit == "ms") return number / 1000.0;
            return std::nullopt;
        }

        // ---- selectors ----------------------------------------------------

        [[nodiscard]] const Instance *uiParent(const Instance &node) {
            const Instance *parent = node.parent();
            if (parent != nullptr && (dynamic_cast<const GuiObject *>(parent) != nullptr ||
                                      dynamic_cast<const ScreenGui *>(parent) != nullptr))
                return parent;
            return nullptr;
        }

        [[nodiscard]] bool typeMatches(const std::string_view type, const Instance &node) {
            if (type.empty() || type == "*") return true;
            if (dynamic_cast<const ScreenGui *>(&node) != nullptr) return type == "ScreenGui";
            const auto *object = dynamic_cast<const GuiObject *>(&node);
            if (object == nullptr) return false;
            if (type == "GuiObject") return true;
            switch (object->kind()) {
                case GuiObject::Kind::Frame: return type == "Frame";
                case GuiObject::Kind::TextLabel: return type == "TextLabel";
                case GuiObject::Kind::TextButton: return type == "TextButton" || type == "GuiButton";
                case GuiObject::Kind::TextBox: return type == "TextBox";
                case GuiObject::Kind::ImageLabel: return type == "ImageLabel";
                case GuiObject::Kind::ImageButton: return type == "ImageButton" || type == "GuiButton";
                case GuiObject::Kind::ScrollingFrame: return type == "ScrollingFrame";
            }
            return false;
        }

        [[nodiscard]] bool simpleMatches(const SimpleSelector &simple, const Instance &node) {
            if (!typeMatches(simple.type, node)) return false;
            if (!simple.id.empty() && node.name() != simple.id) return false;
            const auto *object = dynamic_cast<const GuiObject *>(&node);
            for (const std::string &name : simple.classes)
                if (object == nullptr || !object->hasClass(name)) return false;
            for (const Pseudo pseudo : simple.pseudos) {
                if (pseudo == Pseudo::Root) {
                    if (dynamic_cast<const ScreenGui *>(&node) == nullptr) return false;
                    continue;
                }
                if (object == nullptr) return false;
                switch (pseudo) {
                    case Pseudo::Hover: if (!object->hovered()) return false; break;
                    case Pseudo::Pressed: if (!object->pressed()) return false; break;
                    case Pseudo::Focused: if (!object->focused()) return false; break;
                    case Pseudo::Disabled: if (object->interactable()) return false; break;
                    case Pseudo::Root: break;
                }
            }
            return true;
        }

        [[nodiscard]] bool matchFrom(const Selector &selector, const std::size_t index, const Instance &node) {
            if (!simpleMatches(selector.parts[index], node)) return false;
            if (index == 0) return true;
            const Instance *parent = uiParent(node);
            if (selector.combinators[index - 1] == Combinator::Child)
                return parent != nullptr && matchFrom(selector, index - 1, *parent);
            for (; parent != nullptr; parent = uiParent(*parent))
                if (matchFrom(selector, index - 1, *parent)) return true;
            return false;
        }

        [[nodiscard]] std::optional<Selector> parseSelector(const std::string_view text, std::string &error) {
            Selector selector;
            std::size_t i = 0;
            const auto skipSpace = [&] { while (i < text.size() && isSpace(text[i])) ++i; };
            const auto readIdentifier = [&]() -> std::string {
                const std::size_t start = i;
                while (i < text.size() && isIdentifier(text[i])) ++i;
                return std::string{text.substr(start, i - start)};
            };
            skipSpace();
            while (i < text.size()) {
                SimpleSelector simple;
                bool any = false;
                if (text[i] == '*') {
                    simple.type = "*";
                    ++i;
                    any = true;
                } else if (isIdentifier(text[i])) {
                    simple.type = readIdentifier();
                    any = true;
                }
                while (i < text.size() && (text[i] == '.' || text[i] == '#' || text[i] == ':')) {
                    const char lead = text[i++];
                    std::string word = readIdentifier();
                    if (word.empty()) {
                        error = "expected a name after '" + std::string{lead} + "'";
                        return std::nullopt;
                    }
                    any = true;
                    if (lead == '.') {
                        simple.classes.push_back(std::move(word));
                    } else if (lead == '#') {
                        simple.id = std::move(word);
                    } else {
                        const std::string state = lowered(word);
                        if (state == "hover") simple.pseudos.push_back(Pseudo::Hover);
                        else if (state == "pressed" || state == "active") simple.pseudos.push_back(Pseudo::Pressed);
                        else if (state == "focused" || state == "focus") simple.pseudos.push_back(Pseudo::Focused);
                        else if (state == "disabled") simple.pseudos.push_back(Pseudo::Disabled);
                        else if (state == "root") simple.pseudos.push_back(Pseudo::Root);
                        else {
                            error = "unknown pseudo-class ':" + word + "'";
                            return std::nullopt;
                        }
                    }
                }
                if (!any) {
                    error = "unexpected '" + std::string{text[i]} + "' in selector";
                    return std::nullopt;
                }
                selector.parts.push_back(std::move(simple));
                const std::size_t before = i;
                skipSpace();
                if (i >= text.size()) break;
                if (text[i] == '>') {
                    ++i;
                    skipSpace();
                    if (i >= text.size()) {
                        error = "selector ends after '>'";
                        return std::nullopt;
                    }
                    selector.combinators.push_back(Combinator::Child);
                } else if (i > before) {
                    selector.combinators.push_back(Combinator::Descendant);
                } else {
                    error = "unexpected '" + std::string{text[i]} + "' in selector";
                    return std::nullopt;
                }
            }
            if (selector.parts.empty()) {
                error = "empty selector";
                return std::nullopt;
            }
            for (const SimpleSelector &part : selector.parts) {
                if (!part.id.empty()) ++selector.specificity.ids;
                selector.specificity.classes += static_cast<int>(part.classes.size() + part.pseudos.size());
                if (!part.type.empty() && part.type != "*") ++selector.specificity.types;
            }
            return selector;
        }

        // ---- values -------------------------------------------------------

        [[nodiscard]] StyleValue colorValue(const ParsedColor &color) { return color.rgb; }

        [[nodiscard]] std::optional<ParsedColor> findColorWord(const std::vector<std::string> &words) {
            for (const std::string &word : words)
                if (const auto color = parseColor(word)) return color;
            return std::nullopt;
        }

        void appendColor(std::vector<StyleDeclaration> &out, const StyleProp colorProp,
                         const StyleProp transparencyProp, const ParsedColor &color) {
            out.push_back({colorProp, colorValue(color)});
            if (color.alpha != 1.0f)
                out.push_back({transparencyProp, static_cast<double>(1.0f - color.alpha)});
        }

        [[nodiscard]] std::optional<StyleValue> parseValueOfKind(const StyleKind kind, const std::string_view text) {
            switch (kind) {
                case StyleKind::Number:
                    if (const auto number = parseQuantity(text)) return StyleValue{*number};
                    return std::nullopt;
                case StyleKind::Color:
                    if (const auto color = parseColor(text)) return colorValue(*color);
                    return std::nullopt;
                case StyleKind::String:
                    return StyleValue{unquoted(trimmed(text))};
                case StyleKind::UDim:
                    if (const auto udim = parseUDim(text)) return StyleValue{*udim};
                    return std::nullopt;
            }
            return std::nullopt;
        }

        void expandPadding(const std::vector<std::string> &words, std::vector<StyleDeclaration> &out,
                           std::string &error) {
            std::vector<UDim> values;
            for (const std::string &word : words) {
                const auto udim = parseUDim(word);
                if (!udim) {
                    error = "padding expects lengths like 8px or 5%, got '" + word + "'";
                    return;
                }
                values.push_back(*udim);
            }
            if (values.empty() || values.size() > 4) {
                error = "padding takes one to four values";
                return;
            }
            // CSS order: top, right, bottom, left, with the usual repeats.
            const UDim top = values[0];
            const UDim right = values.size() > 1 ? values[1] : top;
            const UDim bottom = values.size() > 2 ? values[2] : top;
            const UDim left = values.size() > 3 ? values[3] : right;
            out.push_back({StyleProp::PaddingTop, top});
            out.push_back({StyleProp::PaddingRight, right});
            out.push_back({StyleProp::PaddingBottom, bottom});
            out.push_back({StyleProp::PaddingLeft, left});
        }

        // Substitutes var(--name[, fallback]) from `variables`.
        [[nodiscard]] std::string substituteVariables(std::string text, const std::map<std::string, std::string> &variables,
                                                      std::string &error) {
            for (int pass = 0; pass < 8; ++pass) {
                const std::size_t start = text.find("var(");
                if (start == std::string::npos) return text;
                int depth = 0;
                std::size_t end = start + 3;
                for (; end < text.size(); ++end) {
                    if (text[end] == '(') ++depth;
                    else if (text[end] == ')' && --depth == 0) break;
                }
                if (end >= text.size()) {
                    error = "unterminated var(";
                    return text;
                }
                const std::string inside = text.substr(start + 4, end - start - 4);
                const std::size_t comma = inside.find(',');
                const std::string name = trimmed(inside.substr(0, comma));
                std::string replacement;
                if (const auto found = variables.find(name); found != variables.end()) {
                    replacement = found->second;
                } else if (comma != std::string::npos) {
                    replacement = trimmed(inside.substr(comma + 1));
                } else {
                    error = "undefined variable " + name;
                    return text;
                }
                text.replace(start, end - start + 1, replacement);
            }
            error = "variables nest too deeply";
            return text;
        }

        // Removes /* comments */ so they cannot hide braces or semicolons.
        [[nodiscard]] std::string stripComments(const std::string_view text) {
            std::string result;
            std::size_t i = 0;
            char quote = 0;
            while (i < text.size()) {
                if (quote != 0) {
                    result += text[i];
                    if (text[i] == quote) quote = 0;
                    ++i;
                } else if (text[i] == '"' || text[i] == '\'') {
                    quote = text[i];
                    result += text[i++];
                } else if (text.substr(i, 2) == "/*") {
                    const std::size_t end = text.find("*/", i + 2);
                    i = end == std::string_view::npos ? text.size() : end + 2;
                    result += ' ';
                } else {
                    result += text[i++];
                }
            }
            return result;
        }

        // ---- cascade ------------------------------------------------------

        [[nodiscard]] StyleValue mix(const StyleValue &from, const StyleValue &to, const float t) {
            if (const auto *a = std::get_if<double>(&from))
                if (const auto *b = std::get_if<double>(&to))
                    return *a + (*b - *a) * static_cast<double>(t);
            if (const auto *a = std::get_if<glm::vec3>(&from))
                if (const auto *b = std::get_if<glm::vec3>(&to))
                    return glm::mix(*a, *b, t);
            if (const auto *a = std::get_if<UDim>(&from))
                if (const auto *b = std::get_if<UDim>(&to))
                    return a->lerp(*b, t);
            return to;
        }

        class Resolver {
        public:
            explicit Resolver(const double deltaSeconds) : deltaSeconds_{deltaSeconds} {}

            void visit(Instance &node, GuiObject *parentObject) {
                const std::size_t mark = active_.size();
                for (Instance *child : node.children())
                    if (const auto *sheet = dynamic_cast<const StyleSheet *>(child))
                        active_.push_back(sheet);
                auto *object = dynamic_cast<GuiObject *>(&node);
                if (object != nullptr)
                    resolveObject(*object, parentObject);
                for (Instance *child : node.children())
                    if (auto *guiChild = dynamic_cast<GuiObject *>(child))
                        visit(*guiChild, object);
                active_.resize(mark);
            }

        private:
            struct Best {
                bool found{};
                Specificity specificity;
                StyleValue value;
            };

            void collect(const GuiObject &object, std::array<Best, kStylePropCount> &best) const {
                for (const StyleSheet *sheet : active_) {
                    for (const auto *rules : {&sheet->textRules(), &sheet->scriptRules()}) {
                        for (const StyleRule &rule : *rules) {
                            for (const Selector &selector : rule.selectors) {
                                if (!selectorMatches(selector, object)) continue;
                                for (const StyleDeclaration &declaration : rule.declarations) {
                                    Best &slot = best[static_cast<std::size_t>(declaration.prop)];
                                    if (!slot.found || selector.specificity >= slot.specificity) {
                                        slot.found = true;
                                        slot.specificity = selector.specificity;
                                        slot.value = declaration.value;
                                    }
                                }
                            }
                        }
                    }
                }
            }

            [[nodiscard]] StyleValue targetFor(const GuiObject &object, const GuiObject *parent, const StyleProp prop,
                                               const Best &best) const {
                const StyleSlot &slot = object.styleSlot(prop);
                if (!std::holds_alternative<std::monostate>(slot.inlineValue)) return slot.inlineValue;
                if (best.found) return best.value;
                if (stylePropInfo(prop).inherited && parent != nullptr) return parent->styleValue(prop);
                return object.initialStyle(prop);
            }

            void resolveObject(GuiObject &object, const GuiObject *parent) const {
                std::array<Best, kStylePropCount> best;
                if (!active_.empty())
                    collect(object, best);

                // The transition time of the new state governs how its other
                // properties arrive, so it is settled first.
                const auto transitionIndex = static_cast<std::size_t>(StyleProp::Transition);
                StyleSlot &transitionSlot = object.styleSlot(StyleProp::Transition);
                transitionSlot.target = transitionSlot.current =
                    targetFor(object, parent, StyleProp::Transition, best[transitionIndex]);
                const double duration = std::get<double>(transitionSlot.current);

                for (std::size_t i = 0; i < kStylePropCount; ++i) {
                    const auto prop = static_cast<StyleProp>(i);
                    if (prop == StyleProp::Transition) continue;
                    StyleSlot &slot = object.styleSlot(prop);
                    StyleValue target = targetFor(object, parent, prop, best[i]);
                    if (std::holds_alternative<std::monostate>(slot.current)) {
                        slot.target = slot.current = std::move(target);
                        slot.animating = false;
                        continue;
                    }
                    if (!(target == slot.target)) {
                        slot.target = target;
                        const bool animatable = duration > 0.0 && !object.hasInlineStyle(prop) &&
                                                stylePropInfo(prop).kind != StyleKind::String;
                        if (animatable) {
                            slot.from = slot.current;
                            slot.elapsed = 0.0;
                            slot.duration = duration;
                            slot.animating = true;
                        } else {
                            slot.current = std::move(target);
                            slot.animating = false;
                        }
                    }
                    if (slot.animating) {
                        slot.elapsed += deltaSeconds_;
                        const double fraction = std::clamp(slot.elapsed / slot.duration, 0.0, 1.0);
                        if (fraction >= 1.0) {
                            slot.current = slot.target;
                            slot.animating = false;
                        } else {
                            const auto eased = static_cast<float>(fraction * fraction * (3.0 - 2.0 * fraction));
                            slot.current = mix(slot.from, slot.target, eased);
                        }
                    }
                }
            }

            double deltaSeconds_;
            std::vector<const StyleSheet *> active_;
        };
    }

    std::optional<std::vector<Selector>> parseSelectorList(const std::string_view text, std::string &error) {
        std::vector<Selector> selectors;
        for (const std::string &part : splitTopLevel(text, [](const char c) { return c == ','; })) {
            auto selector = parseSelector(trimmed(part), error);
            if (!selector) return std::nullopt;
            selectors.push_back(std::move(*selector));
        }
        return selectors;
    }

    bool selectorMatches(const Selector &selector, const Instance &subject) {
        return !selector.parts.empty() && matchFrom(selector, selector.parts.size() - 1, subject);
    }

    std::optional<UDim> parseUDim(const std::string_view text) {
        std::string body = lowered(trimmed(text));
        if (body.starts_with("calc(") && body.back() == ')')
            body = body.substr(5, body.size() - 6);
        UDim result;
        float sign = 1.0f;
        bool any = false;
        for (const std::string &word : wordsOf(body)) {
            if (word == "+") { sign = 1.0f; continue; }
            if (word == "-") { sign = -1.0f; continue; }
            const bool percent = word.ends_with('%');
            const auto quantity = parseQuantity(word);
            if (!quantity) return std::nullopt;
            // parseQuantity already turned a percentage into a fraction.
            if (percent) result.scale += sign * static_cast<float>(*quantity);
            else result.offset += sign * static_cast<float>(*quantity);
            sign = 1.0f;
            any = true;
        }
        if (!any) return std::nullopt;
        return result;
    }

    std::vector<StyleDeclaration> parseDeclaration(const std::string_view name, const std::string_view value,
                                                    std::string &error) {
        std::vector<StyleDeclaration> out;
        std::string text = trimmed(value);
        if (const std::size_t important = text.find("!important"); important != std::string::npos)
            text = trimmed(text.substr(0, important));
        if (text.empty()) {
            error = "'" + std::string{name} + "' has no value";
            return out;
        }
        const std::string key = lowered(trimmed(name));
        const std::vector<std::string> words = wordsOf(text);

        if (key == "background" || key == "background-color") {
            const auto color = findColorWord(words);
            if (!color) {
                error = "'" + std::string{name} + "' expects a colour, got '" + text + "'";
                return out;
            }
            appendColor(out, StyleProp::BackgroundColor3, StyleProp::BackgroundTransparency, *color);
        } else if (key == "color") {
            const auto color = parseColor(text);
            if (!color) {
                error = "'color' expects a colour, got '" + text + "'";
                return out;
            }
            appendColor(out, StyleProp::TextColor3, StyleProp::TextTransparency, *color);
        } else if (key == "padding") {
            expandPadding(words, out, error);
        } else if (key == "font") {
            std::string family;
            std::optional<double> size;
            for (const std::string &word : words) {
                const bool quotedWord = word.front() == '"' || word.front() == '\'';
                if (!quotedWord)
                    if (const auto quantity = parseQuantity(word)) {
                        size = quantity;
                        continue;
                    }
                if (!family.empty()) family += ' ';
                family += unquoted(word);
            }
            if (family.empty() && !size) {
                error = "'font' expects a family and/or a size";
                return out;
            }
            if (!family.empty()) out.push_back({StyleProp::Font, family});
            if (size) out.push_back({StyleProp::TextSize, *size});
        } else if (key == "border") {
            const auto color = findColorWord(words);
            std::optional<double> width;
            for (const std::string &word : words)
                if (!parseColor(word))
                    if (const auto quantity = parseQuantity(word)) width = quantity;
            if (!color && !width) {
                error = "'border' expects a width and/or a colour";
                return out;
            }
            if (width) out.push_back({StyleProp::BorderSizePixel, *width});
            if (color) appendColor(out, StyleProp::BorderColor3, StyleProp::BorderTransparency, *color);
        } else if (key == "transition") {
            const auto time = parseQuantity(words.front());
            if (!time) {
                error = "'transition' expects a duration like 0.12s or 120ms";
                return out;
            }
            out.push_back({StyleProp::Transition, *time});
        } else {
            const auto prop = findStyleProp(key);
            if (!prop) {
                error = "unknown property '" + std::string{name} + "'";
                return out;
            }
            const StylePropInfo &info = stylePropInfo(*prop);
            const auto parsed = parseValueOfKind(info.kind, text);
            if (!parsed) {
                error = "'" + std::string{name} + "' cannot use the value '" + text + "'";
                return out;
            }
            StyleValue result = *parsed;
            // Transparency-like numbers are 0..1; the setter clamps inline values,
            // sheets get the same bounds here.
            if (auto *number = std::get_if<double>(&result)) {
                switch (*prop) {
                    case StyleProp::BackgroundTransparency:
                    case StyleProp::TextTransparency:
                    case StyleProp::BorderTransparency:
                    case StyleProp::ImageTransparency:
                    case StyleProp::Opacity:
                        *number = std::clamp(*number, 0.0, 1.0);
                        break;
                    default:
                        *number = std::max(*number, 0.0);
                        break;
                }
            }
            out.push_back({*prop, std::move(result)});
        }
        if (!error.empty()) out.clear();
        return out;
    }

    void resolveStyles(ScreenGui &screen, const double deltaSeconds) {
        Resolver resolver{deltaSeconds};
        resolver.visit(screen, nullptr);
    }
}

namespace york::engine {
    StyleSheet::StyleSheet(std::string name) : Instance{{}, InstanceType::Nothing, std::move(name)} {}

    void StyleSheet::setSource(std::string source) {
        source_ = std::move(source);
        rawRules_.clear();
        warnings_.clear();
        const std::string text = ui::stripComments(source_);
        std::size_t i = 0;
        while (i < text.size()) {
            while (i < text.size() && ui::isSpace(text[i])) ++i;
            if (i >= text.size()) break;
            const std::size_t open = text.find('{', i);
            if (open == std::string::npos) {
                warnings_.push_back("stylesheet ends inside a selector: '" + ui::trimmed(text.substr(i)) + "'");
                break;
            }
            // Find the closing brace outside strings.
            std::size_t close = open + 1;
            char quote = 0;
            for (; close < text.size(); ++close) {
                const char c = text[close];
                if (quote != 0) {
                    if (c == quote) quote = 0;
                } else if (c == '"' || c == '\'') {
                    quote = c;
                } else if (c == '}') {
                    break;
                }
            }
            if (close >= text.size()) {
                warnings_.push_back("missing '}' after '" + ui::trimmed(text.substr(i, open - i)) + "'");
                break;
            }
            RawRule rule;
            rule.selector = ui::trimmed(text.substr(i, open - i));
            const std::string body = text.substr(open + 1, close - open - 1);
            for (const std::string &declaration : ui::splitTopLevel(body, [](const char c) { return c == ';'; })) {
                const std::string trimmedDeclaration = ui::trimmed(declaration);
                if (trimmedDeclaration.empty()) continue;
                const std::size_t colon = trimmedDeclaration.find(':');
                if (colon == std::string::npos) {
                    warnings_.push_back("expected 'name: value' in '" + rule.selector + "', got '" +
                                        trimmedDeclaration + "'");
                    continue;
                }
                rule.declarations.emplace_back(ui::trimmed(trimmedDeclaration.substr(0, colon)),
                                               ui::trimmed(trimmedDeclaration.substr(colon + 1)));
            }
            rawRules_.push_back(std::move(rule));
            i = close + 1;
        }
        sourceWarningCount_ = warnings_.size();
        rebuild();
    }

    void StyleSheet::setAsset(std::string asset) {
        if (asset != asset_)
            assetLoaded_ = false;
        asset_ = std::move(asset);
    }

    void StyleSheet::loadAsset(std::string text) {
        assetLoaded_ = true;
        setSource(std::move(text));
    }

    void StyleSheet::addRule(const std::string_view selector, std::vector<ui::StyleDeclaration> declarations) {
        std::string error;
        auto selectors = ui::parseSelectorList(selector, error);
        if (!selectors)
            throw std::invalid_argument("bad selector '" + std::string{selector} + "': " + error);
        scriptRules_.push_back({std::move(*selectors), std::move(declarations)});
    }

    void StyleSheet::setVariable(std::string name, std::string value) {
        if (!name.starts_with("--"))
            name = "--" + name;
        variables_[std::move(name)] = std::move(value);
        rebuild();
    }

    void StyleSheet::rebuild() {
        textRules_.clear();
        warnings_.resize(sourceWarningCount_);
        // Script variables win over the ones declared in text.
        std::map<std::string, std::string> variables;
        for (const RawRule &rule : rawRules_)
            for (const auto &[name, value] : rule.declarations)
                if (name.starts_with("--"))
                    variables[name] = value;
        for (const auto &[name, value] : variables_)
            variables[name] = value;

        for (const RawRule &raw : rawRules_) {
            std::string error;
            auto selectors = ui::parseSelectorList(raw.selector, error);
            if (!selectors) {
                warnings_.push_back("skipped rule '" + raw.selector + "': " + error);
                continue;
            }
            ui::StyleRule rule;
            rule.selectors = std::move(*selectors);
            for (const auto &[name, value] : raw.declarations) {
                if (name.starts_with("--")) continue;
                std::string declarationError;
                const std::string resolved = ui::substituteVariables(value, variables, declarationError);
                std::vector<ui::StyleDeclaration> parsed;
                if (declarationError.empty())
                    parsed = ui::parseDeclaration(name, resolved, declarationError);
                if (!declarationError.empty()) {
                    warnings_.push_back("in '" + raw.selector + "': " + declarationError);
                    continue;
                }
                rule.declarations.insert(rule.declarations.end(), parsed.begin(), parsed.end());
            }
            textRules_.push_back(std::move(rule));
        }
    }
}
