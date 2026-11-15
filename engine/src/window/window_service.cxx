#include "engine/window/window_service.hxx"

#include <stdexcept>

#include "GLFW/glfw3.h"
#include "platform/window.hxx"

namespace york::engine {
    WindowService::WindowService(platform::Window &window)
        : Service{"WindowService"}, window_{window} {}

    void WindowService::setPosition(const int x, const int y) {
        GLFWwindow *native = window_.nativeHandle();
        if (native == nullptr) throw std::logic_error("window is unavailable");
        glfwSetWindowPos(native, x, y);
    }

    std::pair<int, int> WindowService::position() const {
        int x = 0;
        int y = 0;
        if (GLFWwindow *native = window_.nativeHandle())
            glfwGetWindowPos(native, &x, &y);
        return {x, y};
    }

    void WindowService::setSize(const int width, const int height) {
        if (width <= 0 || height <= 0)
            throw std::invalid_argument("window size must be positive");
        GLFWwindow *native = window_.nativeHandle();
        if (native == nullptr) throw std::logic_error("window is unavailable");
        glfwSetWindowSize(native, width, height);
    }

    std::pair<int, int> WindowService::size() const {
        int width = 0;
        int height = 0;
        if (GLFWwindow *native = window_.nativeHandle())
            glfwGetWindowSize(native, &width, &height);
        return {width, height};
    }

    std::pair<int, int> WindowService::framebufferSize() const {
        return window_.framebufferSize();
    }

    void WindowService::setFullscreen(const bool enabled) {
        GLFWwindow *native = window_.nativeHandle();
        if (native == nullptr) throw std::logic_error("window is unavailable");
        if (enabled == isFullscreen())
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

    bool WindowService::isFullscreen() const {
        GLFWwindow *native = window_.nativeHandle();
        return native != nullptr && glfwGetWindowMonitor(native) != nullptr;
    }

    void WindowService::setBorderless(const bool enabled) {
        GLFWwindow *native = window_.nativeHandle();
        if (native == nullptr) throw std::logic_error("window is unavailable");
        glfwSetWindowAttrib(native, GLFW_DECORATED, enabled ? GLFW_FALSE : GLFW_TRUE);
    }

    bool WindowService::isBorderless() const {
        GLFWwindow *native = window_.nativeHandle();
        return native != nullptr &&
               glfwGetWindowAttrib(native, GLFW_DECORATED) == GLFW_FALSE;
    }

    void WindowService::setResizable(const bool enabled) {
        GLFWwindow *native = window_.nativeHandle();
        if (native == nullptr) throw std::logic_error("window is unavailable");
        glfwSetWindowAttrib(native, GLFW_RESIZABLE, enabled ? GLFW_TRUE : GLFW_FALSE);
    }

    bool WindowService::isResizable() const {
        GLFWwindow *native = window_.nativeHandle();
        return native != nullptr &&
               glfwGetWindowAttrib(native, GLFW_RESIZABLE) == GLFW_TRUE;
    }

    void WindowService::setTitle(std::string title) {
        GLFWwindow *native = window_.nativeHandle();
        if (native == nullptr) throw std::logic_error("window is unavailable");
        glfwSetWindowTitle(native, title.c_str());
    }

    void WindowService::minimize() {
        GLFWwindow *native = window_.nativeHandle();
        if (native != nullptr) glfwIconifyWindow(native);
    }

    void WindowService::maximize() {
        GLFWwindow *native = window_.nativeHandle();
        if (native != nullptr) glfwMaximizeWindow(native);
    }

    void WindowService::restore() {
        GLFWwindow *native = window_.nativeHandle();
        if (native != nullptr) glfwRestoreWindow(native);
    }

    void WindowService::focus() {
        GLFWwindow *native = window_.nativeHandle();
        if (native != nullptr) glfwFocusWindow(native);
    }

    void WindowService::requestAttention() {
        GLFWwindow *native = window_.nativeHandle();
        if (native != nullptr) glfwRequestWindowAttention(native);
    }

    void WindowService::setShouldClose(const bool shouldClose) {
        GLFWwindow *native = window_.nativeHandle();
        if (native != nullptr) glfwSetWindowShouldClose(native, shouldClose ? GLFW_TRUE : GLFW_FALSE);
    }
}
