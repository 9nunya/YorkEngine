#include "engine/window/window_service.hxx"

#include <stdexcept>
#include <utility>

#include "GLFW/glfw3.h"
#include "platform/window.hxx"

namespace york::engine {
    WindowService::WindowService(platform::Window &window)
        : Service{"WindowService"}, window_{window} {}

    void WindowService::dispatch(std::function<void()> command) {
        if (deferred_) {
            std::scoped_lock lock(mutex_);
            commands_.push_back(std::move(command));
        } else {
            command();
        }
    }

    // ---- deferral control (main thread) -------------------------------------
    void WindowService::beginDeferred() {
        deferred_ = true;
        // Seed the cache so getters have real values before the first frame's
        // worker runs.
        refreshCache();
    }

    void WindowService::endDeferred() {
        // Flush anything queued, then go back to immediate GLFW calls.
        std::vector<std::function<void()>> pending;
        {
            std::scoped_lock lock(mutex_);
            pending.swap(commands_);
        }
        for (const auto &command : pending)
            command();
        deferred_ = false;
    }

    void WindowService::runMainThreadWork() {
        std::vector<std::function<void()>> pending;
        {
            std::scoped_lock lock(mutex_);
            pending.swap(commands_);
        }
        for (const auto &command : pending)
            command();
        refreshCache();
    }

    void WindowService::refreshCache() {
        GLFWwindow *native = window_.nativeHandle();
        if (native == nullptr)
            return;
        int x = 0;
        int y = 0;
        glfwGetWindowPos(native, &x, &y);
        cachedPosition_ = {x, y};
        int width = 0;
        int height = 0;
        glfwGetWindowSize(native, &width, &height);
        cachedSize_ = {width, height};
        cachedFramebuffer_ = window_.framebufferSize();
        cachedFullscreen_ = glfwGetWindowMonitor(native) != nullptr;
        cachedBorderless_ = glfwGetWindowAttrib(native, GLFW_DECORATED) == GLFW_FALSE;
        cachedResizable_ = glfwGetWindowAttrib(native, GLFW_RESIZABLE) == GLFW_TRUE;
    }

    // ---- setters (dispatched) / getters (cached while deferred) -------------
    void WindowService::setPosition(const int x, const int y) {
        dispatch([this, x, y] { applySetPosition(x, y); });
    }

    std::pair<int, int> WindowService::position() const {
        if (deferred_)
            return cachedPosition_;
        int x = 0;
        int y = 0;
        if (GLFWwindow *native = window_.nativeHandle())
            glfwGetWindowPos(native, &x, &y);
        return {x, y};
    }

    void WindowService::setSize(const int width, const int height) {
        // Validate on the calling (script) thread so the error reaches the
        // script; the GLFW call itself runs later on the main thread.
        if (width <= 0 || height <= 0)
            throw std::invalid_argument("window size must be positive");
        dispatch([this, width, height] { applySetSize(width, height); });
    }

    std::pair<int, int> WindowService::size() const {
        if (deferred_)
            return cachedSize_;
        int width = 0;
        int height = 0;
        if (GLFWwindow *native = window_.nativeHandle())
            glfwGetWindowSize(native, &width, &height);
        return {width, height};
    }

    std::pair<int, int> WindowService::framebufferSize() const {
        if (deferred_)
            return cachedFramebuffer_;
        return window_.framebufferSize();
    }

    void WindowService::setFullscreen(const bool enabled) {
        dispatch([this, enabled] { applySetFullscreen(enabled); });
    }

    bool WindowService::isFullscreen() const {
        if (deferred_)
            return cachedFullscreen_;
        GLFWwindow *native = window_.nativeHandle();
        return native != nullptr && glfwGetWindowMonitor(native) != nullptr;
    }

    void WindowService::setBorderless(const bool enabled) {
        dispatch([this, enabled] { applySetBorderless(enabled); });
    }

    bool WindowService::isBorderless() const {
        if (deferred_)
            return cachedBorderless_;
        GLFWwindow *native = window_.nativeHandle();
        return native != nullptr &&
               glfwGetWindowAttrib(native, GLFW_DECORATED) == GLFW_FALSE;
    }

    void WindowService::setResizable(const bool enabled) {
        dispatch([this, enabled] { applySetResizable(enabled); });
    }

    bool WindowService::isResizable() const {
        if (deferred_)
            return cachedResizable_;
        GLFWwindow *native = window_.nativeHandle();
        return native != nullptr &&
               glfwGetWindowAttrib(native, GLFW_RESIZABLE) == GLFW_TRUE;
    }

    void WindowService::setTitle(std::string title) {
        dispatch([this, title = std::move(title)] { applySetTitle(title); });
    }

    void WindowService::minimize() { dispatch([this] { applyMinimize(); }); }
    void WindowService::maximize() { dispatch([this] { applyMaximize(); }); }
    void WindowService::restore() { dispatch([this] { applyRestore(); }); }
    void WindowService::focus() { dispatch([this] { applyFocus(); }); }
    void WindowService::requestAttention() { dispatch([this] { applyRequestAttention(); }); }

    void WindowService::setShouldClose(const bool shouldClose) {
        dispatch([this, shouldClose] { applySetShouldClose(shouldClose); });
    }

    // ---- GLFW bodies (main thread) ------------------------------------------
    void WindowService::applySetPosition(const int x, const int y) {
        GLFWwindow *native = window_.nativeHandle();
        if (native == nullptr) throw std::logic_error("window is unavailable");
        glfwSetWindowPos(native, x, y);
    }

    void WindowService::applySetSize(const int width, const int height) {
        GLFWwindow *native = window_.nativeHandle();
        if (native == nullptr) throw std::logic_error("window is unavailable");
        glfwSetWindowSize(native, width, height);
    }

    void WindowService::applySetFullscreen(const bool enabled) {
        GLFWwindow *native = window_.nativeHandle();
        if (native == nullptr) throw std::logic_error("window is unavailable");
        if (enabled == (glfwGetWindowMonitor(native) != nullptr))
            return;
        if (enabled) {
            glfwGetWindowPos(native, &windowedX_, &windowedY_);
            glfwGetWindowSize(native, &windowedWidth_, &windowedHeight_);
            GLFWmonitor *monitor = glfwGetPrimaryMonitor();
            const GLFWvidmode *mode = monitor != nullptr ? glfwGetVideoMode(monitor) : nullptr;
            if (monitor == nullptr || mode == nullptr)
                throw std::runtime_error("no monitor is available for fullscreen");
            glfwSetWindowMonitor(native, monitor, 0, 0, mode->width, mode->height,
                                 mode->refreshRate);
        } else {
            glfwSetWindowMonitor(native, nullptr,
                windowedX_, windowedY_,
                windowedWidth_ > 0 ? windowedWidth_ : 1280,
                windowedHeight_ > 0 ? windowedHeight_ : 720,
                0);
        }
    }

    void WindowService::applySetBorderless(const bool enabled) {
        GLFWwindow *native = window_.nativeHandle();
        if (native == nullptr) throw std::logic_error("window is unavailable");
        glfwSetWindowAttrib(native, GLFW_DECORATED, enabled ? GLFW_FALSE : GLFW_TRUE);
    }

    void WindowService::applySetResizable(const bool enabled) {
        GLFWwindow *native = window_.nativeHandle();
        if (native == nullptr) throw std::logic_error("window is unavailable");
        glfwSetWindowAttrib(native, GLFW_RESIZABLE, enabled ? GLFW_TRUE : GLFW_FALSE);
    }

    void WindowService::applySetTitle(const std::string &title) {
        GLFWwindow *native = window_.nativeHandle();
        if (native == nullptr) throw std::logic_error("window is unavailable");
        glfwSetWindowTitle(native, title.c_str());
    }

    void WindowService::applyMinimize() {
        GLFWwindow *native = window_.nativeHandle();
        if (native != nullptr) glfwIconifyWindow(native);
    }

    void WindowService::applyMaximize() {
        GLFWwindow *native = window_.nativeHandle();
        if (native != nullptr) glfwMaximizeWindow(native);
    }

    void WindowService::applyRestore() {
        GLFWwindow *native = window_.nativeHandle();
        if (native != nullptr) glfwRestoreWindow(native);
    }

    void WindowService::applyFocus() {
        GLFWwindow *native = window_.nativeHandle();
        if (native != nullptr) glfwFocusWindow(native);
    }

    void WindowService::applyRequestAttention() {
        GLFWwindow *native = window_.nativeHandle();
        if (native != nullptr) glfwRequestWindowAttention(native);
    }

    void WindowService::applySetShouldClose(const bool shouldClose) {
        GLFWwindow *native = window_.nativeHandle();
        if (native != nullptr) glfwSetWindowShouldClose(native, shouldClose ? GLFW_TRUE : GLFW_FALSE);
    }
}
