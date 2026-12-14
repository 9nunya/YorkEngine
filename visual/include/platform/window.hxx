#ifndef YORK_PLATFORM_WINDOW_HXX
#define YORK_PLATFORM_WINDOW_HXX

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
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
        // Live from the owning thread; the size the last resize event reported
        // from any other (GLFW queries belong to the thread that made the window).
        [[nodiscard]] std::pair<int, int> framebufferSize() const;

        // The thread that created the window and pumps its events.
        [[nodiscard]] bool onOwnerThread() const { return std::this_thread::get_id() == owner_; }
        // Runs `task` on the owning thread and returns when it has run (at once
        // when already there). While the engine boots on another thread, the
        // owner serves these from runMainThreadTasks(); without that pump a call
        // from another thread never returns. Exceptions reach the caller.
        void runOnMainThread(std::function<void()> task) const;
        // Owning thread only: runs what other threads queued. Returns how many.
        std::size_t runMainThreadTasks();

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
        std::thread::id owner_{std::this_thread::get_id()};
        mutable std::mutex taskMutex_;
        mutable std::vector<std::function<void()>> tasks_;
        std::atomic<int> framebufferWidth_{};
        std::atomic<int> framebufferHeight_{};
        bool framebufferResized_{};
        std::vector<std::string> droppedPaths_;
    };
}

#endif // YORK_PLATFORM_WINDOW_HXX
