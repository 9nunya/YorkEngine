#ifndef YORK_ENGINE_WINDOW_SERVICE_HXX
#define YORK_ENGINE_WINDOW_SERVICE_HXX

#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "engine/core/service.hxx"

namespace york::platform {
    class Window;
}

namespace york::engine {
    // Script-facing control over the host window. GLFW requires every window
    // call on the main thread (a hard rule on macOS/Cocoa). In the serial loop
    // scripts already run there, so calls go straight through. In the
    // overlapped loop scripts run on the simulation worker, so beginDeferred()
    // switches the service into deferred mode: mutating calls are queued and
    // replayed by runMainThreadWork() on the main thread, and getters are
    // served from a cache the same call refreshes. Windowed geometry is
    // restored when leaving fullscreen.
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

        // ---- main-thread deferral (overlapped frame loop) -------------------
        // beginDeferred / endDeferred and runMainThreadWork are called on the
        // main thread only; the queued setters and cached getters may be called
        // from the simulation worker in between.
        void beginDeferred();
        void endDeferred();
        // Replays queued window changes, then refreshes the getter cache. Must
        // run on the main thread while no simulation job is in flight.
        void runMainThreadWork();

    private:
        // The real GLFW bodies, always run on the main thread.
        void applySetPosition(int x, int y);
        void applySetSize(int width, int height);
        void applySetFullscreen(bool enabled);
        void applySetBorderless(bool enabled);
        void applySetResizable(bool enabled);
        void applySetTitle(const std::string &title);
        void applyMinimize();
        void applyMaximize();
        void applyRestore();
        void applyFocus();
        void applyRequestAttention();
        void applySetShouldClose(bool shouldClose);
        // Runs `command` now (immediate mode) or queues it (deferred mode).
        void dispatch(std::function<void()> command);
        void refreshCache();   // main thread; reads live GLFW into the cache below

        platform::Window &window_;
        int windowedX_{};
        int windowedY_{};
        int windowedWidth_{};
        int windowedHeight_{};

        bool deferred_{false};
        std::mutex mutex_;
        std::vector<std::function<void()>> commands_;
        std::pair<int, int> cachedPosition_{};
        std::pair<int, int> cachedSize_{};
        std::pair<int, int> cachedFramebuffer_{};
        bool cachedFullscreen_{};
        bool cachedBorderless_{};
        bool cachedResizable_{};
    };
}

#endif // YORK_ENGINE_WINDOW_SERVICE_HXX
