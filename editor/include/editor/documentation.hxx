#ifndef YORK_EDITOR_DOCUMENTATION_HXX
#define YORK_EDITOR_DOCUMENTATION_HXX

#include <string>
#include <string_view>
#include <vector>

struct ImFont;

namespace york::editor {
    // One member of a Luau-facing class, parsed from YorkEngine.d.luau.
    struct DocMember {
        std::string name;
        // Property type, return type, or signal type.
        std::string type;
        // Display signature for functions ("LoadAnimation(clip: string): AnimationTrack").
        std::string signature;
        std::string summary;
        bool function{};
        bool readOnly{};
    };

    // One Luau-facing Instance class. `base` is the class it extends, empty
    // for YorkInstance itself.
    struct DocClass {
        std::string name;
        std::string base;
        std::string summary;
        std::vector<DocMember> members;
    };

    // A guide, tutorial, example page, or reference page.
    struct DocTopic {
        std::string id;
        std::string title;
        std::string category;
        // Light markup: # headings, - bullets, > callouts, | tables |,
        // ``` fences, **bold** and `inline code`.
        std::string body;
    };

    // A top-level declaration from YorkEngine.d.luau (Vector3, task, game,
    // Enum, Instance, ...).
    struct DocGlobal {
        std::string name;
        std::string summary;
        // The declaration as written in the definitions file.
        std::string declaration;
        std::vector<DocMember> members;
    };

    // An exported type alias from the definitions file.
    struct DocTypeAlias {
        std::string name;
        std::string definition;
        std::string summary;
    };

    // An Enum group such as KeyCode or AnimationPriority.
    struct DocEnum {
        std::string name;
        std::vector<std::string> values;
    };

    // Everything the Documentation panel knows: the hand-written guides plus
    // an API reference generated from the same definitions the language
    // service type-checks against. Loading the definitions keeps the two in
    // lockstep; a member that exists in code appears in the reference.
    class Documentation {
    public:
        // Replaces all content. `definitions` is YorkEngine.d.luau source.
        void loadDefinitions(std::string_view definitions);

        [[nodiscard]] const std::vector<DocTopic> &topics() const noexcept { return topics_; }
        [[nodiscard]] const std::vector<DocClass> &classes() const noexcept { return classes_; }
        [[nodiscard]] const std::vector<DocGlobal> &globals() const noexcept { return globals_; }
        [[nodiscard]] const std::vector<DocTypeAlias> &types() const noexcept { return types_; }
        [[nodiscard]] const std::vector<DocEnum> &enums() const noexcept { return enums_; }
        [[nodiscard]] const std::vector<std::string> &creatableClasses() const noexcept { return creatable_; }

        [[nodiscard]] const DocTopic *findTopic(std::string_view id) const;
        [[nodiscard]] const DocClass *findClass(std::string_view name) const;
        [[nodiscard]] const DocGlobal *findGlobal(std::string_view name) const;
        [[nodiscard]] const DocTypeAlias *findType(std::string_view name) const;
        [[nodiscard]] const DocEnum *findEnum(std::string_view name) const;
        [[nodiscard]] const DocMember *findMember(const DocClass &klass, std::string_view name) const;

        [[nodiscard]] bool loaded() const noexcept { return loaded_; }
        [[nodiscard]] const std::string &error() const noexcept { return error_; }

        // Case-insensitive matches used by the panel's search box. A class
        // also matches when one of its members matches.
        [[nodiscard]] bool topicMatches(const DocTopic &topic, std::string_view query) const;
        [[nodiscard]] bool classMatches(const DocClass &klass, std::string_view query) const;
        [[nodiscard]] bool globalMatches(const DocGlobal &global, std::string_view query) const;

    private:
        std::vector<DocTopic> topics_;
        std::vector<DocClass> classes_;
        std::vector<DocGlobal> globals_;
        std::vector<DocTypeAlias> types_;
        std::vector<DocEnum> enums_;
        std::vector<std::string> creatable_;
        bool loaded_{};
        std::string error_;
    };

    // Panel navigation and page selection. The editor owns one of these so
    // Help > Documentation can open a specific page from anywhere.
    struct DocumentationState {
        enum class View { Guides, Api };
        enum class ApiKind { Overview, Class, Global, Enum, Type };

        View view{View::Guides};
        std::string topic{"welcome"};
        ApiKind apiKind{ApiKind::Overview};
        std::string apiName;
        std::string search;
        // Set by the shell to focus the panel on the next frame.
        bool focus{};
        bool scrollTop{};
        // Encoded "guide:<id>" / "api:..." entries, newest last.
        std::vector<std::string> history;

        void openTopic(std::string id);
        void openOverview();
        void openClass(std::string name);
        void openGlobal(std::string name);
        void openEnum(std::string name);
        void openType(std::string name);
        void back();

    private:
        void remember();
        [[nodiscard]] std::string encode() const;
        bool restore(std::string_view entry);
    };

    // Draws the navigation and page inside the current ImGui window.
    // `monoFont` and `boldFont` may be null (the UI font is then used).
    void drawDocumentation(const Documentation &docs, DocumentationState &state,
                           ImFont *monoFont, ImFont *boldFont);
}

#endif // YORK_EDITOR_DOCUMENTATION_HXX
