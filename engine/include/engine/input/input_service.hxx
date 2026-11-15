#ifndef YORK_ENGINE_INPUT_SERVICE_HXX
#define YORK_ENGINE_INPUT_SERVICE_HXX

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <glm/vec2.hpp>

#include "engine/core/event.hxx"
#include "engine/core/service.hxx"
#include "engine/input/input_device.hxx"

namespace york::engine {
    // Delivered to ActionChanged listeners. DirectionChanged carries the
    // normalized bind direction; every other state carries the current one.
    enum class InputActionState : unsigned char {
        Pressed,
        Released,
        Tapped,
        DirectionChanged,
    };

    struct InputActionBinding {
        // A directional action derives a 2D vector from four held keys. +Y is
        // up/forward and +X is right. Uni-directional actions may instead use
        // any number of alternative keys, pressed one at a time.
        struct Directional {
            input::KeyCode up{input::KeyCode::Unknown};
            input::KeyCode down{input::KeyCode::Unknown};
            input::KeyCode left{input::KeyCode::Unknown};
            input::KeyCode right{input::KeyCode::Unknown};
        };

        std::vector<input::KeyCode> keys;
        std::optional<Directional> directional;
    };

    struct InputActionChange {
        std::string action;
        InputActionState state{InputActionState::Pressed};
        glm::vec2 direction{};
    };

    // Engine-owned access point for device input and semantic actions. Actions
    // are registered by name at runtime; the engine does not hard-code a
    // control scheme. Call update once per frame after platform events are
    // pumped so transitions and press edges are delivered in a stable order.
    class InputService final : public Service {
    public:
        explicit InputService(input::InputDevice &device);

        // Replaces any existing action with the same name. Throws
        // std::invalid_argument for empty names, empty bindings, or Unknown keys.
        void registerAction(std::string name, InputActionBinding binding);
        // Returns false when the action does not exist.
        bool unregisterAction(std::string_view name);
        [[nodiscard]] bool hasAction(std::string_view name) const;

        // Disabled actions read as inactive and emit no transitions until they
        // are enabled again; an action that was held emits Released on the next
        // update after being disabled.
        bool setActionEnabled(std::string_view name, bool enabled);
        [[nodiscard]] bool isActionEnabled(std::string_view name) const;

        [[nodiscard]] bool isActionDown(std::string_view name) const;
        [[nodiscard]] bool wasActionPressed(std::string_view name) const;
        [[nodiscard]] glm::vec2 actionDirection(std::string_view name) const;

        [[nodiscard]] bool isKeyDown(input::KeyCode key) const;
        [[nodiscard]] bool wasKeyPressed(input::KeyCode key) const;
        [[nodiscard]] float gamepadAxis(input::GamepadAxis axis) const;

        [[nodiscard]] glm::vec2 consumeMouseDelta();
        [[nodiscard]] glm::vec2 consumeScrollDelta();
        [[nodiscard]] glm::vec2 mousePosition() const;
        [[nodiscard]] bool isMouseCaptured() const;
        void setMouseCaptured(bool captured);
        // Capture is the LockCenter behavior; setting either one replaces the
        // other. IsMouseCaptured is true only while the behavior is LockCenter.
        [[nodiscard]] input::MouseBehavior mouseBehavior() const;
        void setMouseBehavior(input::MouseBehavior behavior);

        void update(float deltaSeconds);

        // Fired once per transition. The state also covers taps and direction
        // changes so a single connection replaces per-action press bindings.
        Event<InputActionChange> ActionChanged;
        // Fired once for every key or gamepad button press in the frame.
        Event<input::KeyCode> KeyPressed;

    private:
        struct Action {
            InputActionBinding binding;
            bool enabled{true};
            bool down{};
            glm::vec2 direction{};
            double pressedAt{};
        };

        [[nodiscard]] bool boundDown(const InputActionBinding &binding) const;
        [[nodiscard]] glm::vec2 boundDirection(const InputActionBinding::Directional &binding) const;

        input::InputDevice &device_;
        std::map<std::string, Action, std::less<>> actions_;
        std::unordered_set<std::string> pressedThisFrame_;
        double now_{};
        float tapThreshold_{0.2f};
    };
}

#endif // YORK_ENGINE_INPUT_SERVICE_HXX
