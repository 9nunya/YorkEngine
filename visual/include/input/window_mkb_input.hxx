//
// Created by Nunya Bidness on 11/1/26.
//

#ifndef YORK_WINDOW_MKB_INPUT_HXX
#define YORK_WINDOW_MKB_INPUT_HXX

#include <glm/vec2.hpp>

#include <atomic>
#include <string>
#include <unordered_set>
#include <vector>

#include "GLFW/glfw3.h"

namespace york::input {

    // Per-window mouse/keyboard state fed by GLFW callbacks.
    // Mouse and scroll deltas accumulate between calls to consumeMouseDelta /
    // consumeScrollDelta; nothing is delivered twice. "Pressed" edges are
    // visible until the next platform::Window::pollEvents() boundary, which clears them.
    class WindowMkbInput {
    public:
        explicit WindowMkbInput(GLFWwindow *window);
        ~WindowMkbInput();

        WindowMkbInput(const WindowMkbInput &) = delete;
        WindowMkbInput &operator=(const WindowMkbInput &) = delete;

        [[nodiscard]] bool isKeyDown(const int key) const
            { return heldKeys_.contains(key); }
        [[nodiscard]] bool isMouseButtonDown(const int button) const
            { return heldMouseButtons_.contains(button); }

        // Edge-triggered: true only while the press event is in the current
        // frame's press set (cleared by the next platform::Window::pollEvents()).
        [[nodiscard]] bool wasKeyPressed(const int key) const
            { return pressedKeys_.contains(key); }
        [[nodiscard]] bool wasMouseButtonPressed(const int button) const
            { return pressedMouseButtons_.contains(button); }

        [[nodiscard]] glm::vec2 getMousePosition() const
            { return mousePosition_; };
        // Returns the delta accumulated since the last call and zeroes it.
        [[nodiscard]] glm::vec2 consumeMouseDelta();
        // Returns the scroll offsets accumulated since the last call and zeroes them.
        [[nodiscard]] glm::vec2 consumeScrollDelta();
        [[nodiscard]] bool isWindowFocused() const
            { return windowFocused_; };
        [[nodiscard]] bool isMouseLocked() const
            { return requestedMode_.load() == CursorMode::Center; }

        void setMouseLocked(bool lock);

        // Like setMouseLocked, the cursor is hidden and raw deltas keep
        // flowing, but getMousePosition() stays pinned at the position the
        // cursor had when the lock began, and the cursor returns there when
        // the lock ends. Mutually exclusive with setMouseLocked: the most
        // recent call wins.
        void setMouseLockedInPlace(bool lock);
        [[nodiscard]] bool isMouseLockedInPlace() const
            { return requestedMode_.load() == CursorMode::InPlace; }

        // Text typed this frame (codepoints) and the GLFW keys pressed or
        // auto-repeated this frame, in order, for text entry. Both are
        // cleared by the next platform::Window::pollEvents().
        [[nodiscard]] const std::u32string &typedText() const
            { return typedText_; }
        [[nodiscard]] const std::vector<int> &repeatedKeys() const
            { return repeatedKeys_; }

    private:
        friend void beginInputFrame();

        void beginFrame();
        enum class CursorMode { Free, Center, InPlace };
        // Requested by Lua on the simulation/boot worker. GLFW and its
        // callbacks stay on the window-owning thread at the event pump.
        void applyCursorMode();
        void rebaseCursor();

        static void keyCallback(
            GLFWwindow *window,
            int key,
            int scancode,
            int action,
            int mods);
        static void mouseButtonCallback(
            GLFWwindow *window,
            int button,
            int action,
            int mods);
        static void cursorPositionCallback(
            GLFWwindow *window,
            double x,
            double y);
        static void charCallback(
            GLFWwindow *window,
            unsigned int codepoint);
        static void scrollCallback(
            GLFWwindow *window,
            double x,
            double y);
        static void windowFocusCallback(
            GLFWwindow *window,
            int focused);

        GLFWwindow *window_;
        glm::vec2 mousePosition_{};
        // The last position GLFW reported, used for deltas. It differs from
        // mousePosition_ while locked in place, where that stays pinned.
        glm::vec2 lastCursorPosition_{};
        glm::vec2 lockAnchor_{};
        // Seeded from GLFW's cursor/virtual cursor after a mode transition,
        // so the first real movement is measured rather than discarded.
        bool hasMousePosition_{false};
        glm::vec2 mouseDeltaAccumulator_{};
        glm::vec2 scrollAccumulator_{};
        std::atomic<CursorMode> requestedMode_{CursorMode::Free};
        CursorMode appliedMode_{CursorMode::Free};
        bool windowFocused_{false};
        std::unordered_set<int> heldKeys_{};
        std::unordered_set<int> heldMouseButtons_{};
        std::unordered_set<int> pressedKeys_{};
        std::unordered_set<int> pressedMouseButtons_{};
        std::u32string typedText_{};
        std::vector<int> repeatedKeys_{};
    };

    // Clears the per-frame press sets of all live instances. Called by
    // platform::Window::pollEvents before pumping GLFW events.
    void beginInputFrame();

}

#endif //YORK_WINDOW_MKB_INPUT_HXX
