#ifndef YORK_ENGINE_WINDOW_SERVICE_HXX
#define YORK_ENGINE_WINDOW_SERVICE_HXX

#include <string>
#include <utility>

#include "engine/core/service.hxx"

namespace york::platform {
    class Window;
}

namespace york::engine {
    // Script-facing control over the host window. Calls are forwarded to GLFW
    // on the render thread; scripts run on that thread, so no marshalling is
    // needed. Windowed geometry is restored when leaving fullscreen.
    class WindowService final : public Service {
    public:
        explicit WindowService(platform::Window &window);

        void setPosition(int x, int y);
        [[nodiscard]] std::pair<int, int> position() const;
        void setSize(int width, int height);
        [[nodiscard]] std::pair<int, int> size() const;
        [[nodiscard]] std::pair<int, int> framebufferSize() const;

        void setFullscreen(bool enabled);
        [[nodiscard]] bool isFullscreen() const;
        void setBorderless(bool enabled);
        [[nodiscard]] bool isBorderless() const;
        void setResizable(bool enabled);
        [[nodiscard]] bool isResizable() const;

        void setTitle(std::string title);
        void minimize();
        void maximize();
        void restore();
        void focus();
        void requestAttention();
        void setShouldClose(bool shouldClose);

    private:
        platform::Window &window_;
        int windowedX_{};
        int windowedY_{};
        int windowedWidth_{};
        int windowedHeight_{};
    };
}

#endif // YORK_ENGINE_WINDOW_SERVICE_HXX
