#ifndef YORK_ENGINE_UI_SHELL_SERVICE_HXX
#define YORK_ENGINE_UI_SHELL_SERVICE_HXX

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "engine/core/service.hxx"
#include "engine/diagnostics/debug_log.hxx"
#include "engine/ui/gui_object.hxx"
#include "engine/ui/ui_service.hxx"

namespace york::engine {
    class NetworkService;

    // Every interface the engine itself puts on screen (not the game's). This enum is
    // the single list: games switch members off by name, and a new built-in interface
    // is one new row here. `forced` ones cannot be switched off by a game.
    enum class ShellUi : std::uint8_t {
        DebugPanel,    // F9: output, warnings, errors, network. Always available.
        KickNotice,    // "you were kicked / disconnected / could not connect"
        ErrorNotice,   // toast for errors the server reports to this player
        LoadingScreen, // the default screen while the engine boots; a game that draws its own switches it off
        Count,
    };

    struct ShellUiInfo {
        ShellUi id;
        std::string_view name;
        bool forced;
        std::string_view summary;
    };
    [[nodiscard]] std::span<const ShellUiInfo> shellUiInfos();
    [[nodiscard]] const ShellUiInfo *findShellUi(std::string_view name);

    // Owns the engine's own screens, in a tree outside the World so a game can neither
    // see nor delete them. Reached from Luau as game.ShellService.
    class ShellService final : public Service {
    public:
        ShellService(UiService &ui, DebugLog &log, NetworkService *network);
        ~ShellService() override;

        // False when the interface is forced on (or unknown): it stays.
        bool setEnabled(ShellUi which, bool enabled);
        [[nodiscard]] bool isEnabled(ShellUi which) const noexcept {
            return (enabledBits_.load(std::memory_order_acquire) >> static_cast<unsigned>(which)) & 1u;
        }
        [[nodiscard]] bool isForced(ShellUi which) const;

        // Called by the Engine each frame, before the UI updates.
        void update(float deltaSeconds, const UiInputFrame &input, bool toggleDebugPanel);
        void setScenePixels(unsigned width, unsigned height) { sceneWidth_ = width; sceneHeight_ = height; }
        void toggleDebugPanel();
        [[nodiscard]] bool debugPanelOpen() const noexcept { return panelOpen_; }

        // The game's Quit button on the kick notice.
        void setQuitHandler(std::function<void()> quit) { quit_ = std::move(quit); }
        void showKick(const std::string &title, const std::string &message);
        void showError(const std::string &message);
        // The default loading screen. Main thread only; it shows nothing while the game has it off.
        void setLoading(bool show, float progress, const std::string &stage);

    private:
        struct Panel;
        void buildPanel();
        void buildNotice();
        void buildLoading();
        void refreshPanel(float deltaSeconds, const UiInputFrame &input);
        [[nodiscard]] static std::string formatEntry(const LogEntry &entry);

        UiService &ui_;
        DebugLog &log_;
        NetworkService *network_;
        std::atomic<std::uint32_t> enabledBits_{};
        std::unique_ptr<Instance> root_;
        std::function<void()> quit_;

        // Debug panel
        ScreenGui *panelGui_{};
        Frame *panel_{};
        unsigned sceneWidth_{}, sceneHeight_{};
        bool panelOpen_{false};
        int tab_{0};
        std::array<bool, 5> show_{true, true, true, true, true};   // Output, Warning, Error, Network, System
        std::size_t scroll_{0};                                    // lines up from the newest
        std::vector<TextLabel *> rows_;
        std::array<TextButton *, 3> tabButtons_{};
        std::array<TextButton *, 5> filterButtons_{};
        TextLabel *body_{};
        std::uint64_t shownUpTo_{0};
        std::vector<LogEntry> all_;
        bool dirty_{true};
        double clock_{0}, nextBody_{0};
        float fps_{0};

        // Notices
        ScreenGui *noticeGui_{};
        TextLabel *noticeTitle_{}, *noticeText_{};
        ScreenGui *toastGui_{};
        TextLabel *toastText_{};
        double toastUntil_{0};
        bool noticeShown_{false};

        // Loading screen
        ScreenGui *loadingGui_{};
        Frame *loadingFill_{};
        TextLabel *loadingStage_{};
        std::string loadingStageText_;
    };
}

#endif // YORK_ENGINE_UI_SHELL_SERVICE_HXX
