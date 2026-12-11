//
// Created by Nunya Bidness on 11/1/26.
//
#include "input/window_mkb_input.hxx"

#include <algorithm>
#include <stdexcept>
#include <unordered_map>

namespace york::input {
    namespace {
        // Maps GLFWwindow* -> owning input instance so the static C callbacks
        // can find the instance for the window the event came from. Entries
        // are added by the constructor and removed when the WindowMkbInput
        // is destroyed.
        std::unordered_map<GLFWwindow *, WindowMkbInput *> mkbInputInstances_{};

        WindowMkbInput *findInstance(GLFWwindow *window) {
            const auto found = mkbInputInstances_.find(window);
            return found == mkbInputInstances_.end() ? nullptr : found->second;
        }
    }

    WindowMkbInput::WindowMkbInput(GLFWwindow *window)
        : window_(window) {
        if (window_ == nullptr)
            throw std::invalid_argument("WindowMkbInput requires a live GLFW window");
        windowFocused_ = glfwGetWindowAttrib(window_, GLFW_FOCUSED) != 0;
        mkbInputInstances_[window_] = this;
        glfwSetKeyCallback(window_, keyCallback);
        glfwSetMouseButtonCallback(window_, mouseButtonCallback);
        glfwSetCursorPosCallback(window_, cursorPositionCallback);
        glfwSetScrollCallback(window_, scrollCallback);
        glfwSetCharCallback(window_, charCallback);
        glfwSetWindowFocusCallback(window_, windowFocusCallback);
    }

    WindowMkbInput::~WindowMkbInput() {
        if (window_ != nullptr)
            mkbInputInstances_.erase(window_);
    }

    void WindowMkbInput::beginFrame() {
        pressedKeys_.clear();
        pressedMouseButtons_.clear();
        typedText_.clear();
        repeatedKeys_.clear();
    }

    void beginInputFrame() {
        for (const auto &entry : mkbInputInstances_)
            entry.second->beginFrame();
    }

    glm::vec2 WindowMkbInput::consumeMouseDelta() {
        const glm::vec2 delta = mouseDeltaAccumulator_;
        mouseDeltaAccumulator_ = {};
        return delta;
    }

    glm::vec2 WindowMkbInput::consumeScrollDelta() {
        const glm::vec2 scroll = scrollAccumulator_;
        scrollAccumulator_ = {};
        return scroll;
    }

    void WindowMkbInput::applyCursorMode() {
        // Both lock flavors use GLFW's disabled cursor: it hides the cursor,
        // delivers unbounded deltas (raw when supported), and puts the real
        // cursor back where it was once the mode ends.
        const bool disabled = isMouseLocked_ || lockedInPlace_;
        if (glfwRawMouseMotionSupported())
            glfwSetInputMode(window_,
                GLFW_RAW_MOUSE_MOTION, disabled ? GLFW_TRUE : GLFW_FALSE);
        glfwSetInputMode(window_,
            GLFW_CURSOR, disabled ? GLFW_CURSOR_DISABLED : GLFW_CURSOR_NORMAL);

        // Re-anchor the cursor tracking so toggling the lock never emits a
        // huge delta from a stale position.
        hasMousePosition_ = false;
        mouseDeltaAccumulator_ = {};
    }

    void WindowMkbInput::setMouseLocked(const bool lock) {
        lockedInPlace_ = false;
        isMouseLocked_ = lock;
        applyCursorMode();
    }

    void WindowMkbInput::setMouseLockedInPlace(const bool lock) {
        if (lock == lockedInPlace_)
            return;
        if (lock) {
            double x = 0.0;
            double y = 0.0;
            glfwGetCursorPos(window_, &x, &y);
            lockAnchor_ = {static_cast<float>(x), static_cast<float>(y)};
            mousePosition_ = lockAnchor_;
            isMouseLocked_ = false;
        }
        lockedInPlace_ = lock;
        applyCursorMode();
    }

    void WindowMkbInput::keyCallback(
        GLFWwindow *window,
        int key, int,
        int action, int) {
        WindowMkbInput *self = findInstance(window);
        if (self == nullptr)
            return;
        if (action == GLFW_PRESS) {
            self->heldKeys_.insert(key);
            self->pressedKeys_.insert(key);
        } else if (action == GLFW_RELEASE) {
            self->heldKeys_.erase(key);
        }
        // GLFW_REPEAT does not change the held state; text entry still sees it.
        if ((action == GLFW_PRESS || action == GLFW_REPEAT) && self->repeatedKeys_.size() < 256)
            self->repeatedKeys_.push_back(key);
    }

    void WindowMkbInput::charCallback(GLFWwindow *window, const unsigned int codepoint) {
        WindowMkbInput *self = findInstance(window);
        if (self == nullptr || self->typedText_.size() >= 1024)
            return;
        self->typedText_.push_back(static_cast<char32_t>(codepoint));
    }

    void WindowMkbInput::mouseButtonCallback(
        GLFWwindow *window,
        int button,
        int action, int) {
        WindowMkbInput *self = findInstance(window);
        if (self == nullptr)
            return;
        if (action == GLFW_PRESS) {
            self->heldMouseButtons_.insert(button);
            self->pressedMouseButtons_.insert(button);
        } else if (action == GLFW_RELEASE) {
            self->heldMouseButtons_.erase(button);
        }
    }

    void WindowMkbInput::cursorPositionCallback(
        GLFWwindow *window,
        double x,
        double y) {
        WindowMkbInput *self = findInstance(window);
        if (self == nullptr)
            return;

        const glm::vec2 position{static_cast<float>(x), static_cast<float>(y)};
        if (self->hasMousePosition_)
            self->mouseDeltaAccumulator_ += position - self->lastCursorPosition_;
        self->lastCursorPosition_ = position;
        self->mousePosition_ = self->lockedInPlace_ ? self->lockAnchor_ : position;
        self->hasMousePosition_ = true;
    }

    void WindowMkbInput::scrollCallback(
        GLFWwindow *window,
        double x,
        double y) {
        WindowMkbInput *self = findInstance(window);
        if (self == nullptr)
            return;
        self->scrollAccumulator_ += glm::vec2 {
            static_cast<float>(x), static_cast<float>(y)
        };
    }

    void WindowMkbInput::windowFocusCallback(
        GLFWwindow *window,
        int focus) {
        WindowMkbInput *self = findInstance(window);
        if (self == nullptr)
            return;

        self->windowFocused_ = focus != 0;
        // Releases that happened while unfocused never reach the app; clear
        // everything held so keys/buttons do not get stuck down.
        if (self->windowFocused_ == false) {
            self->heldKeys_.clear();
            self->heldMouseButtons_.clear();
            self->pressedKeys_.clear();
            self->pressedMouseButtons_.clear();
            self->mouseDeltaAccumulator_ = {};
            self->scrollAccumulator_ = {};
        }
        // Re-anchor so the first cursor event after a focus change emits no
        // delta from a stale position.
        self->hasMousePosition_ = false;
    }
}
