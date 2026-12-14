#include "platform/window.hxx"

#include <GLFW/glfw3.h>

#include "render/vulkan_loader.hxx"

#include <exception>
#include <future>
#include <stdexcept>
#include <utility>

namespace york::platform {
    namespace {
        uint32_t liveWindowCount{};
    }

    Window::Window(const int width, const int height, std::string title, const bool visible)
        : title_{std::move(title)} {
        initialize(width, height, visible);
    }

    Window::~Window() {
        gamepad_.reset();
        input_.reset();
        if (window_ != nullptr)
            glfwDestroyWindow(window_);
        if (liveWindowCount > 0 && --liveWindowCount == 0)
            glfwTerminate();
    }

    void Window::initialize(const int width, const int height, const bool visible) {
#if defined(GLFW_VERSION_MAJOR) && (GLFW_VERSION_MAJOR > 3 || (GLFW_VERSION_MAJOR == 3 && GLFW_VERSION_MINOR >= 4))
        // GLFW looks for the Vulkan library by bare name, which misses
        // Homebrew's /opt/homebrew/lib. Without this it reports no surface
        // extensions and window surface creation fails, so hand it the loader
        // the renderer already found.
        if (liveWindowCount == 0) {
            try {
                render::initializeVulkanLoader();
                glfwInitVulkanLoader(render::getVulkanProcAddr());
            } catch (const std::exception &) {
                // No Vulkan library: GLFW's own lookup runs and reports it.
            }
        }
#endif
        if (liveWindowCount == 0 && !glfwInit())
            throw std::runtime_error("Failed to initialize GLFW.");

        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);
        glfwWindowHint(GLFW_VISIBLE, visible ? GLFW_TRUE : GLFW_FALSE);
        window_ = glfwCreateWindow(width, height, title_.c_str(), nullptr, nullptr);
        // Hints are global; leave the default behind for the next window.
        glfwWindowHint(GLFW_VISIBLE, GLFW_TRUE);
        if (window_ == nullptr) {
            if (liveWindowCount == 0)
                glfwTerminate();
            throw std::runtime_error("Failed to create the GLFW window.");
        }
        ++liveWindowCount;

        int framebufferWidth = 0;
        int framebufferHeight = 0;
        glfwGetFramebufferSize(window_, &framebufferWidth, &framebufferHeight);
        framebufferWidth_ = framebufferWidth;
        framebufferHeight_ = framebufferHeight;
        try {
            input_ = std::make_unique<input::WindowMkbInput>(window_);
            gamepad_ = std::make_unique<input::GamepadInput>();
        } catch (...) {
            gamepad_.reset();
            input_.reset();
            glfwDestroyWindow(window_);
            window_ = nullptr;
            --liveWindowCount;
            if (liveWindowCount == 0)
                glfwTerminate();
            throw;
        }
        glfwSetWindowUserPointer(window_, this);
        glfwSetFramebufferSizeCallback(window_, framebufferResizeCallback);
        glfwSetDropCallback(window_, dropCallback);
    }

    std::pair<int, int> Window::framebufferSize() const {
        if (!onOwnerThread())
            return {framebufferWidth_.load(), framebufferHeight_.load()};
        int width = 0;
        int height = 0;
        if (window_ != nullptr)
            glfwGetFramebufferSize(window_, &width, &height);
        return {width, height};
    }

    void Window::runOnMainThread(std::function<void()> task) const {
        if (onOwnerThread()) {
            task();
            return;
        }
        std::promise<void> finished;
        auto result = finished.get_future();
        {
            const std::scoped_lock lock{taskMutex_};
            tasks_.push_back([&task, &finished] {
                try {
                    task();
                    finished.set_value();
                } catch (...) {
                    finished.set_exception(std::current_exception());
                }
            });
        }
        // Wakes a loop parked in glfwWaitEvents; harmless otherwise.
        glfwPostEmptyEvent();
        result.get();
    }

    std::size_t Window::runMainThreadTasks() {
        std::vector<std::function<void()>> pending;
        {
            const std::scoped_lock lock{taskMutex_};
            pending.swap(tasks_);
        }
        for (const auto &task : pending)
            task();
        return pending.size();
    }

    void Window::framebufferResizeCallback(GLFWwindow *window,
                                           const int width,
                                           const int height) {
        const auto self = static_cast<Window *>(glfwGetWindowUserPointer(window));
        if (self == nullptr)
            return;
        self->framebufferResized_ = true;
        self->framebufferWidth_ = width;
        self->framebufferHeight_ = height;
    }

    void Window::pollEvents() {
        input::beginInputFrame();
        input::beginGamepadInputFrame();
        glfwPollEvents();
        input::pollGamepads();
    }

    bool Window::consumeResize() {
        const bool resized = framebufferResized_;
        framebufferResized_ = false;
        return resized;
    }

    void Window::dropCallback(GLFWwindow *window, const int count, const char **paths) {
        auto *self = static_cast<Window *>(glfwGetWindowUserPointer(window));
        if (self == nullptr)
            return;
        for (int i = 0; i < count; ++i)
            self->droppedPaths_.emplace_back(paths[i]);
    }

    std::vector<std::string> Window::consumeDroppedPaths() {
        return std::exchange(droppedPaths_, {});
    }
}
