#include "engine/input/input_service.hxx"

#include <cmath>
#include <stdexcept>
#include <utility>

namespace york::engine {
    namespace {
        bool validKey(const input::KeyCode key) noexcept {
            return key != input::KeyCode::Unknown;
        }
    }

    InputService::InputService(input::InputDevice &device)
        : Service{"InputService"}, device_{device} {}

    bool InputService::boundDown(const InputActionBinding &binding) const {
        if (binding.directional) {
            const InputActionBinding::Directional &direction = *binding.directional;
            return device_.isKeyDown(direction.up) || device_.isKeyDown(direction.down) ||
                   device_.isKeyDown(direction.left) || device_.isKeyDown(direction.right);
        }
        for (const input::KeyCode key : binding.keys)
            if (device_.isKeyDown(key)) return true;
        return false;
    }

    glm::vec2 InputService::boundDirection(
        const InputActionBinding::Directional &binding) const {
        const float x = static_cast<float>(device_.isKeyDown(binding.right)) -
                        static_cast<float>(device_.isKeyDown(binding.left));
        const float y = static_cast<float>(device_.isKeyDown(binding.up)) -
                        static_cast<float>(device_.isKeyDown(binding.down));
        const float lengthSquared = x * x + y * y;
        if (lengthSquared <= 1e-6f)
            return {};
        return glm::vec2{x, y} / std::sqrt(lengthSquared);
    }

    void InputService::registerAction(std::string name, InputActionBinding binding) {
        if (name.empty() || name.find('\0') != std::string::npos)
            throw std::invalid_argument("action name must be nonempty");
        if (binding.directional) {
            const InputActionBinding::Directional &direction = *binding.directional;
            if (!validKey(direction.up) || !validKey(direction.down) ||
                !validKey(direction.left) || !validKey(direction.right))
                throw std::invalid_argument("directional action requires all four keys");
            binding.keys.clear();
        } else {
            if (binding.keys.empty())
                throw std::invalid_argument("action requires at least one key");
            for (const input::KeyCode key : binding.keys)
                if (!validKey(key))
                    throw std::invalid_argument("action contains an unknown key");
        }

        Action action;
        action.binding = std::move(binding);
        action.down = boundDown(action.binding);
        if (action.binding.directional)
            action.direction = boundDirection(*action.binding.directional);
        action.pressedAt = now_;
        actions_.insert_or_assign(std::move(name), std::move(action));
    }

    bool InputService::unregisterAction(const std::string_view name) {
        return actions_.erase(std::string{name}) != 0;
    }

    bool InputService::hasAction(const std::string_view name) const {
        return actions_.contains(std::string{name});
    }

    bool InputService::setActionEnabled(const std::string_view name, const bool enabled) {
        const auto found = actions_.find(name);
        if (found == actions_.end())
            return false;
        found->second.enabled = enabled;
        return true;
    }

    bool InputService::isActionEnabled(const std::string_view name) const {
        const auto found = actions_.find(name);
        return found != actions_.end() && found->second.enabled;
    }

    bool InputService::isActionDown(const std::string_view name) const {
        const auto found = actions_.find(name);
        return found != actions_.end() && found->second.enabled && found->second.down;
    }

    bool InputService::wasActionPressed(const std::string_view name) const {
        const auto found = actions_.find(name);
        return found != actions_.end() && found->second.enabled &&
               pressedThisFrame_.contains(std::string{name});
    }

    glm::vec2 InputService::actionDirection(const std::string_view name) const {
        const auto found = actions_.find(name);
        if (found == actions_.end() || !found->second.enabled)
            return {};
        return found->second.direction;
    }

    bool InputService::isKeyDown(const input::KeyCode key) const {
        return device_.isKeyDown(key);
    }

    bool InputService::wasKeyPressed(const input::KeyCode key) const {
        return device_.wasKeyPressed(key);
    }

    float InputService::gamepadAxis(const input::GamepadAxis axis) const {
        return device_.gamepadAxis(axis);
    }

    glm::vec2 InputService::consumeMouseDelta() {
        return device_.consumeMouseDelta();
    }

    glm::vec2 InputService::consumeScrollDelta() {
        return device_.consumeScrollDelta();
    }

    glm::vec2 InputService::mousePosition() const {
        return device_.mousePosition();
    }

    bool InputService::isMouseCaptured() const {
        return device_.isMouseCaptured();
    }

    void InputService::setMouseCaptured(const bool captured) {
        device_.setMouseCaptured(captured);
    }

    input::MouseBehavior InputService::mouseBehavior() const {
        return device_.mouseBehavior();
    }

    void InputService::setMouseBehavior(const input::MouseBehavior behavior) {
        device_.setMouseBehavior(behavior);
    }

    void InputService::update(const float deltaSeconds) {
        if (!std::isfinite(deltaSeconds) || deltaSeconds < 0.0f)
            throw std::invalid_argument("invalid input delta");
        pressedThisFrame_.clear();
        now_ += static_cast<double>(deltaSeconds);

        std::vector<InputActionChange> changes;
        changes.reserve(actions_.size());
        for (auto &[name, action] : actions_) {
            bool nextDown = false;
            glm::vec2 nextDirection{};
            if (action.enabled) {
                nextDown = boundDown(action.binding);
                if (action.binding.directional)
                    nextDirection = boundDirection(*action.binding.directional);
            }

            const bool wasDown = action.down;
            const glm::vec2 wasDirection = action.direction;
            if (nextDown && !wasDown) {
                pressedThisFrame_.insert(name);
                changes.push_back({name, InputActionState::Pressed, nextDirection});
            }
            if (action.binding.directional && nextDirection != wasDirection)
                changes.push_back({name, InputActionState::DirectionChanged, nextDirection});
            if (!nextDown && wasDown) {
                changes.push_back({name, InputActionState::Released, nextDirection});
                if (now_ - action.pressedAt <= static_cast<double>(tapThreshold_))
                    changes.push_back({name, InputActionState::Tapped, nextDirection});
            }
            action.down = nextDown;
            action.direction = nextDirection;
        }

        for (const input::KeyCodeInfo &info : input::keyCodeInfos())
            if (device_.wasKeyPressed(info.code)) KeyPressed.fire(info.code);
        for (const InputActionChange &change : changes)
            ActionChanged.fire(change);
    }
}
