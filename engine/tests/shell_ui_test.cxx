// The engine's own interfaces: the F9 panel, forced vs optional, notices, and that they
// live outside the World where a game cannot reach them. CPU only (no GPU).
#include <atomic>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <thread>

#include "engine/core/world/world.hxx"
#include "engine/ui/gui_object.hxx"
#include "engine/ui/shell_service.hxx"

namespace {
    void check(const bool ok, const char *what) { if (!ok) throw std::runtime_error(what); }
}

int main() {
    try {
        using namespace york::engine;
        World world;
        UiService ui{world};
        DebugLog log;
        ShellService shell{ui, log, nullptr};
        ui.setSurface({1280.0f, 720.0f}, 1.0f);
        const auto quads = [&] { ui.update(0.016f, {}); return ui.buildDrawData().vertices.size(); };

        check(world.descendants().empty(), "the shell's screens leaked into the World");
        const std::size_t closed = quads();
        check(closed == 0, "nothing should draw before anything is shown");

        log.add(LogLevel::Output, "hello from a game");
        log.add(LogLevel::Warning, "careful");
        log.add(LogLevel::Error, "boom");
        shell.update(0.016f, {}, true);   // F9
        check(shell.debugPanelOpen(), "F9 did not open the panel");
        shell.update(0.016f, {}, false);
        const std::size_t open = quads();
        check(open > 0, "the open panel drew nothing");
        shell.update(0.016f, {}, true);
        check(!shell.debugPanelOpen() && quads() == 0, "F9 did not close the panel");

        check(!shell.setEnabled(ShellUi::DebugPanel, false), "the debug panel must not be switchable off");
        check(shell.isEnabled(ShellUi::DebugPanel) && shell.isForced(ShellUi::DebugPanel), "the debug panel is not forced");
        check(shell.setEnabled(ShellUi::KickNotice, false), "an optional interface could not be disabled");
        shell.showKick("You were kicked", "behave");
        check(quads() == 0, "a disabled kick notice still drew");
        check(shell.setEnabled(ShellUi::KickNotice, true), "could not re-enable");
        shell.showKick("You were kicked", "behave");
        check(quads() > 0, "the kick notice did not draw");
        // The default loading screen draws while shown, and a game can switch it off for good.
        shell.setEnabled(ShellUi::KickNotice, false);
        shell.setLoading(false, 0.0f, {});
        check(quads() == 0, "the loading screen drew while hidden");
        check(!shell.isForced(ShellUi::LoadingScreen), "the loading screen must be overridable");
        shell.setLoading(true, 0.5f, "Loading assets (1 of 2)");
        check(quads() > 0, "the default loading screen did not draw");
        check(shell.setEnabled(ShellUi::LoadingScreen, false), "the loading screen could not be disabled");
        shell.setLoading(true, 0.5f, "Loading assets (1 of 2)");
        check(quads() == 0, "a disabled loading screen still drew");
        // While a game boots, one thread builds the World and another draws the loading screen,
        // which must not look at the World. What was built shows once the boot is over.
        {
            ui.setExternalOnly(true);
            std::atomic<bool> built{false};
            std::thread builder{[&] {
                for (int round = 0; round < 3000; ++round) {
                    Instance &screen = world.addChild(std::make_unique<ScreenGui>());
                    for (int child = 0; child < 8; ++child) screen.addChild(std::make_unique<Frame>());
                    if (round != 2999) screen.destroy();
                }
                built = true;
            }};
            std::size_t drawn = 0;
            while (!built) {
                ui.layout();
                drawn += ui.buildDrawData().vertices.size();
            }
            builder.join();
            check(drawn == 0, "the World's screens drew during the boot");
            ui.layout();
            ui.setExternalOnly(false);
            auto *frame = dynamic_cast<Frame *>(world.descendants().at(1));
            check(frame != nullptr, "the World lost its screen");
            frame->setSize({{0.0f, 200.0f}, {0.0f, 100.0f}});
            check(quads() > 0, "a screen built during the boot did not draw after it");
        }
        std::cout << "shell ui ok (panel " << open << " vertices)\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
}
