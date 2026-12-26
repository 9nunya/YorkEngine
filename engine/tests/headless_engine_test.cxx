#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>

#include "engine/core/engine.hxx"
#include "engine/core/positional_instance.hxx"
#include "engine/core/world/world.hxx"
#include "engine/reflection/reflection.hxx"
#include "engine/render/graphics_service.hxx"
#include "engine/scripting/luau_runtime.hxx"
#include "engine/window/window_service.hxx"

// A headless Engine (a dedicated server) has no window, GPU or input, yet its
// World still simulates and its Luau still runs. This is the proof: it never
// touches Vulkan or GLFW, so it also runs on a machine with no display.
namespace {
    void check(const bool value, const std::string &message) {
        if (!value) throw std::runtime_error(message);
    }

    // "Auto": what a GPU rated against an M1 Pro (0.44 ms) is given.
    void testPresetPicking() {
        using york::engine::GraphicsService;
        const auto pick = [](const double passMs, const bool tiled, const bool integrated, const double width,
                             const double height, const int refresh) {
            return GraphicsService::presetFor({.passMs = passMs, .memory = 4'000'000'000ull,
                                               .integrated = integrated, .tiled = tiled}, width * height, refresh);
        };
        const auto drawn = [](const GraphicsService::Pick &from, const double width, const double height) {
            const double screen = width * height * 1.0e-6;
            return from.pixelBudget > 0.0f ? std::min(screen, double{from.pixelBudget}) : screen;
        };
        const auto mac = pick(0.44, true, true, 1280, 720, 120);
        check(mac.preset == "High" && drawn(mac, 1280, 720) > 0.92, "an M1 Pro runs High at a full 720p");
        const auto big = pick(0.44, true, true, 3840, 2160, 60);
        check(big.preset == "High" && drawn(big, 3840, 2160) < 8.0, "an M1 Pro scales 4K up");
        // A 720p screen gets every pixel of its own, but for the slowest chips.
        for (const double passMs : {0.0, 0.05, 0.44, 1.2, 1.5})
            for (const int refresh : {0, 60, 120, 240})
                check(drawn(pick(passMs, false, true, 1280, 720, refresh), 1280, 720) > 0.92, "720p was scaled up");
        const auto xe = pick(1.2, false, true, 1920, 1080, 60);
        check(xe.preset == "Low" && drawn(xe, 1920, 1080) > 0.92, "an Iris Xe runs Low at a full 720p");
        const auto uhd = pick(4.6, false, true, 1920, 1080, 60);
        check(uhd.preset == "Low" && uhd.pixelBudget >= 0.5f && uhd.pixelBudget < 0.7f, "a UHD 630 draws fewer pixels");
        {
            GraphicsService graphics;
            graphics.setDetectedPreset(uhd);
            check(graphics.applyPreset("Low") && graphics.settings().pixelBudget == uhd.pixelBudget &&
                  graphics.settings().preset == "Low", "Low chosen by hand ignored what the GPU can do");
        }
        check(pick(0.1, false, false, 1920, 1080, 60).preset == "Ultra", "a fast card runs Ultra");
    }
}

namespace {
    // "Auto" gives way while the game runs slower than life; a choice never does.
    void testPresetPace() {
        using york::engine::GraphicsService;
        const auto play = [](GraphicsService &graphics, const double seconds, const double droppedShare) {
            int changes = 0;
            for (double at = 0.0; at < seconds; at += 0.03) changes += graphics.notePace(0.03, 0.03 * droppedShare);
            return changes;
        };
        GraphicsService graphics;
        graphics.setDetectedPreset({"High", 2.1f});
        check(graphics.applyPreset("Auto"), "Auto was refused");
        check(play(graphics, 60.0, 0.0) == 0 && play(graphics, 60.0, 0.1) == 0, "a game that keeps up lost quality");
        check(play(graphics, 3.5, 0.7) == 0, "one slow moment lowered the quality");
        check(play(graphics, 60.0, 0.0) == 0, "a slow moment long past was held against it");
        for (int i = 0; i < 40; ++i) check(!graphics.notePace(1.5, 1.4), "loading lowered the quality");
        check(play(graphics, 13.0, 0.7) == 1 && graphics.settings().preset != "High", "it stayed slow on High");
        check(graphics.settings().shadowResolution == GraphicsService::presetSettings("Medium")->shadowResolution &&
              graphics.settings().pixelBudget < 2.0f && !graphics.settings().reflections, "High did not give way to Medium");
        check(play(graphics, 60.0, 0.7) == 1, "Medium should give way to Low, and Low to nothing");
        check(graphics.applyPreset("Auto") && !graphics.settings().bloom == !GraphicsService::presetSettings("Low")->bloom &&
              graphics.settings().shadowResolution == GraphicsService::presetSettings("Low")->shadowResolution, "Auto forgot what it learned");
        check(graphics.applyPreset("High") && play(graphics, 60.0, 0.9) == 0 && graphics.settings().preset == "High",
              "a preset someone chose was changed");
    }

    // Low draws fewer pixels while the GPU stays slow, however it was chosen, and nothing else does.
    void testLowGivesPixels() {
        using york::engine::GraphicsService;
        const auto play = [](GraphicsService &graphics, const double gpuMs, const double window = 2.07) {
            int changes = 0;
            for (double at = 0.0; at < 60.0; at += 0.03) changes += graphics.noteGpu(0.03, gpuMs, window);
            return changes;
        };
        GraphicsService graphics;
        graphics.setDetectedPreset({"Low", 0.95f});
        check(graphics.applyPreset("Low"), "Low was refused");
        check(play(graphics, 15.0) == 0 && play(graphics, 0.0) == 0, "a GPU that keeps up lost pixels");
        check(play(graphics, 30.0) == 2 && graphics.settings().pixelBudget == 0.5f && graphics.settings().preset == "Low",
              "Low should give way twice, to half a million pixels");
        check(graphics.applyPreset("High") && play(graphics, 60.0) == 0, "High gave up pixels");
        check(graphics.applyPreset("Low") && graphics.settings().pixelBudget == 0.5f, "Low forgot what it learned");
        GraphicsService switched;
        check(switched.applyPreset("High"), "High was refused");
        for (int i = 0; i < 11; ++i) check(!switched.noteGpu(0.5, 30.0, 2.07), "High gave up pixels");
        check(switched.applyPreset("Low") && play(switched, 15.0) == 0, "Low paid for what High took");
        GraphicsService small;
        check(small.applyPreset("Low") && play(small, 30.0, 0.5) == 0, "a small window was scaled up");
    }
}

int main() {
    try {
        testPresetPicking();
        testPresetPace();
        testLowGivesPixels();
        using namespace york::engine;
        Engine engine{EngineConfig{.windowVisible = false, .headless = true, .headlessTickRate = 240.0}};
        engine.initialize();
        check(engine.isHeadless(), "not headless");

        bool threw = false;
        try { (void) engine.window(); } catch (const std::logic_error &) { threw = true; }
        check(threw, "window() should throw on a headless engine");
        check(engine.getService<WindowService>() == nullptr, "headless engine has a WindowService");
        check(engine.getService<GraphicsService>() != nullptr, "graphics service missing");

        // Luau: client-only globals are absent, shared ones are present.
        const std::string error = engine.scripting().execute(
            "assert(game.WindowService == nil, 'WindowService leaked')\n"
            "assert(game.InputService == nil, 'InputService leaked')\n"
            "assert(game.UiService == nil, 'UiService leaked')\n"
            "assert(game.Graphics ~= nil, 'Graphics missing')\n", "headless_globals");
        check(error.empty(), "luau: " + error);

        // Physics: a ball dropped onto a static floor falls and comes to rest on it.
        const auto &registry = reflection::Registry::instance();
        const auto context = engine.propertyContext();
        const auto make = [&](const char *cls, const char *mode, const glm::vec3 position) {
            auto instance = registry.create(cls);
            registry.property(*instance, "BodyMode")->set(*instance, std::string{mode}, context);
            registry.property(*instance, "Position")->set(*instance, position, context);
            auto *raw = static_cast<PositionalInstance *>(instance.get());
            engine.world().addChild(std::move(instance));
            return raw;
        };
        make("Part", "Static", {0.0f, 0.0f, 0.0f});
        auto *ball = make("Part", "Dynamic", {0.0f, 6.0f, 0.0f});
        for (int i = 0; i < 240; ++i)
            engine.step(1.0f / 60.0f);
        const float y = ball->worldPFrame().position.y;
        std::cout << "ball y after 4 s: " << y << '\n';
        check(y < 5.0f, "the ball did not fall");
        check(y > -1.0f, "the ball fell through the floor");

        // run() paces itself and obeys the frame limit.
        engine.setFrameLimit(10);
        engine.run();
        // requestQuit ends an unbounded run.
        engine.setFrameLimit(0);
        engine.requestQuit();
        engine.run();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cout << "headless engine ok\n";
    return 0;
}
