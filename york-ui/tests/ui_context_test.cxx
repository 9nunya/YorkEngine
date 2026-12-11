#include <cmath>
#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

#include "platform/window.hxx"
#include "render/visual_engine.hxx"
#include "ui/ui_context.hxx"

namespace {
    // ctest treats this as "skipped" (SKIP_RETURN_CODE).
    constexpr int kSkip = 77;

    void require(const bool condition, const std::string &message) {
        if (!condition)
            throw std::runtime_error(message);
    }

    // Quad over the top half of clip space, same fixture as ViewportTargetTest.
    york::types::VisualAssetBundle makeQuad() {
        using york::types::Vertex;
        const glm::vec3 normal{0.0f, 0.0f, 1.0f};
        const glm::vec4 tangent{1.0f, 0.0f, 0.0f, 1.0f};
        york::types::MeshData mesh;
        mesh.vertices = {
            Vertex{{-0.9f, 0.1f, 0.5f}, normal, {0.0f, 1.0f}, tangent},
            Vertex{{ 0.9f, 0.1f, 0.5f}, normal, {1.0f, 1.0f}, tangent},
            Vertex{{ 0.9f, 0.9f, 0.5f}, normal, {1.0f, 0.0f}, tangent},
            Vertex{{-0.9f, 0.9f, 0.5f}, normal, {0.0f, 0.0f}, tangent},
        };
        mesh.indices = {0, 1, 2, 0, 2, 3};
        mesh.primitives = {{.firstIndex = 0, .indexCount = 6}};
        york::types::VisualAssetBundle bundle;
        bundle.meshes.push_back(std::move(mesh));
        return bundle;
    }

    int redAt(const york::render::CapturedImage &image, const uint32_t x, const uint32_t y) {
        const auto *p = image.pixels.data() + (static_cast<size_t>(y) * image.extent.width + x) * 4;
        const bool bgra = image.format == vk::Format::eB8G8R8A8Srgb ||
                          image.format == vk::Format::eB8G8R8A8Unorm;
        return bgra ? p[2] : p[0];
    }

    // No draw command may still carry the stand-in scene texture once the
    // overlay pass recorded the UI.
    bool sceneTexturePatched() {
        const ImDrawData *drawData = ImGui::GetDrawData();
        if (drawData == nullptr)
            return false;
        const ImTextureID sentinel = ~static_cast<ImTextureID>(0) - 1;
        for (const ImDrawList *list : drawData->CmdLists)
            for (const ImDrawCmd &command : list->CmdBuffer)
                if (command.TexRef._TexData == nullptr && command.TexRef._TexID == sentinel &&
                    command.ElemCount > 0)
                    return false;
        return true;
    }
}

// Drives the ImGui layer the way the editor does, on a hidden window: a
// docked window shows the scene through UiContext::sceneViewport, the
// overlay records it into the window pass, and the offscreen target follows
// the panel size. The window never appears.
int main() {
    try {
        std::unique_ptr<york::platform::Window> window;
        try {
            window = std::make_unique<york::platform::Window>(640, 480, "UiContextTest", false);
        } catch (const std::exception &error) {
            std::cerr << "skipping, no window: " << error.what() << '\n';
            return kSkip;
        }
        york::render::VisualEngine visual{*window};
        try {
            visual.initialize();
        } catch (const std::exception &error) {
            std::cerr << "skipping, no Vulkan device: " << error.what() << '\n';
            return kSkip;
        }

        const auto handles = visual.loadSceneData(makeQuad());
        const york::render::RenderItem item{.mesh = handles.meshes.at(0), .color = {1.0f, 0.0f, 0.0f, 1.0f}};
        york::types::Light light;
        light.directionToLight = {0.0f, 0.0f, 1.0f};
        light.color = {1.0f, 1.0f, 1.0f};
        light.intensity = 1.0f;
        const york::render::RenderFrame frame{
            .ambientColor = {0.2f, 0.2f, 0.2f},
            .items = {&item, 1},
            .lights = {&light, 1},
        };

        york::ui::UiContext ui{*window, visual};
        require(visual.getViewportExtent().has_value(), "UiContext did not switch the engine to offscreen mode");

        const auto runFrames = [&](const ImVec2 panelSize, const bool showPanel, const int count) {
            for (int i = 0; i < count; ++i) {
                york::platform::Window::pollEvents();
                ui.beginFrame();
                ui.dockspaceOverViewport();
                if (showPanel) {
                    ImGui::SetNextWindowDockID(ui.dockspaceId(), ImGuiCond_FirstUseEver);
                    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
                    ImGui::Begin("Viewport");
                    ImGui::PopStyleVar();
                    ui.sceneViewport(panelSize);
                    ImGui::End();
                }
                ui.endFrame();
                visual.renderFrame(frame);
                require(sceneTexturePatched(), "the scene texture was not resolved in the overlay pass");
            }
        };

        const auto expect = [&](const float points, const float axisScale) {
            return static_cast<uint32_t>(std::floor(points * axisScale));
        };

        runFrames({200.0f, 100.0f}, true, 4);
        // The GLFW backend fills the framebuffer scale in on NewFrame (2 on a
        // Retina display), so it is only meaningful after the first frame.
        const ImVec2 scale = ImGui::GetIO().DisplayFramebufferScale;
        auto captured = visual.captureViewport();
        require(captured.extent.width == expect(200.0f, scale.x) &&
                captured.extent.height == expect(100.0f, scale.y),
                "viewport target does not match the panel size in pixels");
        require(redAt(captured, captured.extent.width / 2, captured.extent.height / 4) > 120,
                "scene missing from the target drawn through the UI");
        require(redAt(captured, captured.extent.width / 2, captured.extent.height * 3 / 4) < 100,
                "target is upside down");

        // Panel resize: new targets, new descriptors, old ones released.
        runFrames({120.0f, 60.0f}, true, 4);
        captured = visual.captureViewport();
        require(captured.extent.width == expect(120.0f, scale.x) &&
                captured.extent.height == expect(60.0f, scale.y),
                "viewport target did not follow the panel resize");

        // Panel gone: still offscreen, but nothing to render into.
        runFrames({0.0f, 0.0f}, false, 3);
        const auto extent = visual.getViewportExtent();
        require(extent && extent->width == 0 && extent->height == 0,
                "a frame without the viewport panel should zero the target");

        // And back again.
        runFrames({160.0f, 90.0f}, true, 3);
        captured = visual.captureViewport();
        require(captured.extent.width == expect(160.0f, scale.x), "viewport did not come back after hiding");

        // Input routing: ImGui itself wants the keyboard (its focused window
        // is the viewport panel), but that panel belongs to the game.
        ImGui::SetWindowFocus("Viewport");
        runFrames({160.0f, 90.0f}, true, 2);
        require(ImGui::GetIO().WantCaptureKeyboard, "expected ImGui to report keyboard capture for a focused window");
        require(!ui.wantsKeyboard(), "a focused viewport panel must leave the keyboard to the game");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cout << "ui context ok\n";
    return 0;
}
