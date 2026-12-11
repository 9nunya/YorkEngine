#ifndef YORK_ENGINE_SCRIPTING_UI_BRIDGE_HXX
#define YORK_ENGINE_SCRIPTING_UI_BRIDGE_HXX

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "engine/scripting/detail/script_signal.hxx"

struct lua_State;

namespace york::engine {
    class Instance;
    class UiService;

    // Scripting side of the in-game UI: the UDim, UDim2 and Vector2 value
    // types, the members and events of GuiObjects, ScreenGui and the UI
    // modifiers, and game.UiService.
    class UiBridge {
    public:
        using Invoke = scripting::detail::InvokeCallback;
        UiBridge(lua_State *state, Invoke invoke);
        ~UiBridge();
        UiBridge(const UiBridge &) = delete;
        UiBridge &operator=(const UiBridge &) = delete;
        // UDim, UDim2 and Vector2 globals. Runs before globals are sealed.
        void installValues();
        // Publishes game.UiService; the service must outlive the VM.
        void install(UiService &service);
        [[nodiscard]] std::vector<std::string> takeDiagnostics();

        // Pushes a member of a UI Instance (property or event signal).
        // Returns false without changing the stack when `instance` is not a UI
        // Instance or the key is not one of its members.
        bool pushMember(lua_State *state, Instance &instance, std::string_view key);
        // Assigns the value at `valueIndex`. Returns false when `instance` is
        // not a UI Instance or the key is not one of its writable members.
        bool setMember(lua_State *state, Instance &instance, std::string_view key, int valueIndex);

    private:
        class Impl;
        std::unique_ptr<Impl> impl_;
    };

    namespace scripting::detail {
        // Instance.new for the UI classes; null for any other class name.
        [[nodiscard]] std::unique_ptr<Instance> createUiInstance(std::string_view className);
    }
}

#endif // YORK_ENGINE_SCRIPTING_UI_BRIDGE_HXX
