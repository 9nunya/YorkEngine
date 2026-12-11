#ifndef YORK_PLATFORM_WINDOW_HXX
#define YORK_PLATFORM_WINDOW_HXX

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <GLFW/glfw3.h>

#include "input/gamepad_input.hxx"
#include "input/window_mkb_input.hxx"

namespace york::platform {
    // Native host window and input event source. Rendering systems borrow the
    // native handle and never own or poll the application's window.
    class Window {
    public:
        // A hidden window still owns a surface and a swapchain, which is what
        // GPU tests need without putting anything on the user's screen.
        Window(int width, int height, std::string title, bool visible = true);
        ~Window();

        Window(const Window &) = delete;
        Window &operator=(const Window &) = delete;

        [[nodiscard]] bool shouldClose() const
            { return glfwWindowShouldClose(window_) != 0; }
        [[nodiscard]] GLFWwindow *nativeHandle() const
            { return window_; }
        [[nodiscard]] input::WindowMkbInput &input()
            { return *input_; }
        [[nodiscard]] const input::WindowMkbInput &input() const
            { return *input_; }
        [[nodiscard]] input::GamepadInput &gamepad()
            { return *gamepad_; }
        [[nodiscard]] const input::GamepadInput &gamepad() const
            { return *gamepad_; }
        [[nodiscard]] std::pair<int, int> framebufferSize() const;

        // Clears per-frame input edge state before processing pending events.
        static void pollEvents();

        // True once after each framebuffer resize event.
        [[nodiscard]] bool consumeResize();
        // Files dropped onto the window since the last call (OS drag & drop).
        [[nodiscard]] std::vector<std::string> consumeDroppedPaths();

        [[nodiscard]] const std::string &title() const
            { return title_; }

    private:
        static void framebufferResizeCallback(GLFWwindow *window, int width, int height);
        static void dropCallback(GLFWwindow *window, int count, const char **paths);
        void initialize(int width, int height, bool visible);

        GLFWwindow *window_{};
        std::unique_ptr<input::WindowMkbInput> input_;
        std::unique_ptr<input::GamepadInput> gamepad_;
        std::string title_;
        int framebufferWidth_{};
        int framebufferHeight_{};
        bool framebufferResized_{};
        std::vector<std::string> droppedPaths_;
    };
}

#endif // YORK_PLATFORM_WINDOW_HXX
