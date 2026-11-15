#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>

#include "platform/window.hxx"
#include "render/visual_engine.hxx"

namespace {
    // ctest treats this as "skipped" (SKIP_RETURN_CODE), for machines
    // without a display or a Vulkan driver.
    constexpr int kSkip = 77;

    void require(const bool condition, const std::string &message) {
        if (!condition)
            throw std::runtime_error(message);
    }

    struct Rgb {
        int r, g, b;
    };

    Rgb texel(const york::render::CapturedImage &image, const uint32_t x, const uint32_t y) {
        const size_t offset = (static_cast<size_t>(y) * image.extent.width + x) * 4;
        const auto *p = image.pixels.data() + offset;
        const bool bgra = image.format == vk::Format::eB8G8R8A8Srgb ||
                          image.format == vk::Format::eB8G8R8A8Unorm;
        return bgra ? Rgb{p[2], p[1], p[0]} : Rgb{p[0], p[1], p[2]};
    }

    // Quad covering x in [-0.9, 0.9], y in [0.1, 0.9] of clip space, facing
    // the camera. With identity view/projection only the top half of the
    // image may come out red; a flipped target would show it at the bottom.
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
        bundle.name = "viewport target test quad";
        bundle.meshes.push_back(std::move(mesh));
        return bundle;
    }
}

// Renders a known scene into the offscreen viewport target, reads it back and
// checks size, orientation and colour. Also checks that the overlay sees the
// target, that a resize rebuilds it, and that direct mode still works after.
// The window stays hidden for the whole run.
int main() {
    try {
        std::unique_ptr<york::platform::Window> window;
        try {
            window = std::make_unique<york::platform::Window>(320, 240, "ViewportTargetTest", false);
        } catch (const std::exception &error) {
            std::cerr << "skipping, no window: " << error.what() << '\n';
            return kSkip;
        }

        york::render::VisualEngine engine{*window};
        try {
            engine.initialize();
        } catch (const std::exception &error) {
            std::cerr << "skipping, no Vulkan device: " << error.what() << '\n';
            return kSkip;
        }

        const auto handles = engine.loadSceneData(makeQuad());
        const york::render::RenderItem item{
            .mesh = handles.meshes.at(0),
            .color = {1.0f, 0.0f, 0.0f, 1.0f},
        };
        york::types::Light light;
        light.directionToLight = {0.0f, 0.0f, 1.0f};
        light.color = {1.0f, 1.0f, 1.0f};
        light.intensity = 1.0f;
        const york::render::RenderFrame frame{
            .camera = {},
            .ambientColor = {0.2f, 0.2f, 0.2f},
            .items = {&item, 1},
            .lights = {&light, 1},
        };

        int overlayCalls = 0;
        uint64_t lastGeneration = 0;
        vk::Extent2D lastOverlayExtent{};
        engine.setOverlay([&](vk::raii::CommandBuffer &, const york::render::OverlayContext &context) {
            ++overlayCalls;
            if (context.viewport) {
                lastGeneration = context.viewport->generation;
                lastOverlayExtent = context.viewport->extent;
            }
        });

        // Deliberately not the window size: the target must not care.
        engine.setViewportExtent(vk::Extent2D{200, 100});
        for (int i = 0; i < 3; ++i)
            engine.renderFrame(frame);

        auto captured = engine.captureViewport();
        require(captured.extent.width == 200 && captured.extent.height == 100,
                "captured image is not the requested viewport size");
        require(overlayCalls == 3, "overlay was not recorded once per frame");
        require(lastOverlayExtent == vk::Extent2D{200, 100}, "overlay did not receive the viewport image");

        const Rgb top = texel(captured, 100, 25);
        const Rgb bottom = texel(captured, 100, 75);
        const Rgb corner = texel(captured, 2, 2);
        std::cout << "top " << top.r << ',' << top.g << ',' << top.b
                  << "  bottom " << bottom.r << ',' << bottom.g << ',' << bottom.b
                  << "  corner " << corner.r << ',' << corner.g << ',' << corner.b << '\n';
        require(top.r > 120 && top.g < 40 && top.b < 40, "quad is missing from the top half (wrong colour or flipped)");
        require(bottom.r < 100, "bottom half is red; the target is upside down");
        require(corner.r < 100 && corner.r == bottom.r, "corner is not the clear colour");

        // Resize: both frame slots must come back at the new size with a new
        // generation, without the old images being used again.
        const uint64_t generationBefore = lastGeneration;
        engine.setViewportExtent(vk::Extent2D{64, 48});
        for (int i = 0; i < 3; ++i)
            engine.renderFrame(frame);
        captured = engine.captureViewport();
        require(captured.extent.width == 64 && captured.extent.height == 48, "resize did not rebuild the target");
        require(lastGeneration > generationBefore, "resized target kept its old generation");
        require(texel(captured, 32, 12).r > 120, "resized target lost the scene");

        // A collapsed panel: offscreen mode, no image, overlay still runs.
        const int callsBefore = overlayCalls;
        engine.setViewportExtent(vk::Extent2D{0, 0});
        engine.renderFrame(frame);
        require(overlayCalls == callsBefore + 1, "overlay skipped for a zero-area viewport");

        // Back to the standalone player path.
        engine.setViewportExtent(std::nullopt);
        for (int i = 0; i < 3; ++i)
            engine.renderFrame(frame);
        require(overlayCalls == callsBefore + 1, "overlay ran in direct mode");
        bool threw = false;
        try {
            (void) engine.captureViewport();
        } catch (const std::logic_error &) {
            threw = true;
        }
        require(threw, "capture in direct mode should report that there is no viewport");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cout << "viewport target ok\n";
    return 0;
}
