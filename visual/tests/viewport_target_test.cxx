#include <glm/gtc/matrix_transform.hpp>
#include <memory>
#include <array>
#include <cmath>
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

    // One UI quad over [min, max] (UI pixels) in its own batch, scissored to
    // `scissor` (framebuffer pixels).
    void addUiQuad(york::types::UiDrawData &data, const glm::vec2 min, const glm::vec2 max, const glm::vec4 color,
                   const float mode, const float radius, const uint32_t texture, const glm::ivec4 scissor) {
        const auto base = static_cast<uint32_t>(data.vertices.size());
        const glm::vec2 centre = (min + max) * 0.5f;
        const glm::vec2 half = (max - min) * 0.5f;
        const glm::vec2 corners[4]{min, {max.x, min.y}, max, {min.x, max.y}};
        const glm::vec2 uvs[4]{{0.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}, {0.0f, 1.0f}};
        for (int i = 0; i < 4; ++i)
            data.vertices.push_back({corners[i], uvs[i], color, {corners[i] - centre, half}, {radius, 2.0f, mode, 0.0f}});
        data.batches.push_back({static_cast<uint32_t>(data.indices.size()), 6, texture, scissor.x, scissor.y,
                                static_cast<uint32_t>(scissor.z), static_cast<uint32_t>(scissor.w)});
        for (const uint32_t offset : {0u, 1u, 2u, 0u, 2u, 3u})
            data.indices.push_back(base + offset);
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
        // Bloom off: these checks compare exact pixels; bloom has its own below.
        const york::render::RenderFrame frame{
            .camera = {},
            .ambientColor = {0.2f, 0.2f, 0.2f},
            .items = {&item, 1},
            .lights = {&light, 1},
            .post = {.bloomIntensity = 0.0f},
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

        // HDR post process. Bloom spreads a bright quad's light into the clear
        // area beside it; auto exposure brightens a dim scene toward middle
        // grey over a few frames (its measurement is read back two frames late).
        {
            york::render::RenderFrame glowing = frame;
            glowing.post.bloomIntensity = 0.3f;
            glowing.post.bloomRadius = 0.01f;
            for (int i = 0; i < 3; ++i)
                engine.renderFrame(glowing);
            const auto bloomed = engine.captureViewport();
            const Rgb nearQuad = texel(bloomed, 100, 50);
            require(nearQuad.r > bottom.r + 8, "bloom does not spread light past the quad's edge");
            require(texel(bloomed, 100, 25).r > 120, "bloom washed out the quad itself");
            // It moves light about and makes none.
            require(texel(bloomed, 100, 25).r <= top.r + 2, "bloom made the quad brighter than it is");

            york::render::RenderFrame dim = frame;
            york::types::Light faint = light;
            faint.intensity = 0.05f;
            dim.lights = {&faint, 1};
            dim.ambientColor = {0.005f, 0.005f, 0.005f};
            for (int i = 0; i < 3; ++i)
                engine.renderFrame(dim);
            const int fixedRed = texel(engine.captureViewport(), 100, 25).r;
            dim.post.autoExposure = true;
            dim.post.adaptationRate = 1000.0f;
            for (int i = 0; i < 8; ++i)
                engine.renderFrame(dim);
            const int adaptedRed = texel(engine.captureViewport(), 100, 25).r;
            std::cout << "dim quad red " << fixedRed << " -> auto exposed " << adaptedRed << '\n';
            require(adaptedRed > fixedRed + 20, "auto exposure did not brighten a dim scene");
        }

        // CPU-skinned geometry: the same mesh drawn from per-frame deformed
        // vertices (moved into the bottom half) instead of its own buffer.
        // Every pass of the frame must read the deformed copy, and a later
        // static frame must not keep using it.
        {
            std::vector<york::types::Vertex> deformed = makeQuad().meshes.front().vertices;
            for (auto &vertex : deformed)
                vertex.position.y -= 1.0f;
            york::render::RenderItem skinned = item;
            skinned.deformedVertices = deformed;
            york::render::RenderFrame skinnedFrame = frame;
            skinnedFrame.items = {&skinned, 1};
            for (int i = 0; i < 3; ++i)
                engine.renderFrame(skinnedFrame);
            const auto moved = engine.captureViewport();
            const Rgb movedTop = texel(moved, 100, 25);
            const Rgb movedBottom = texel(moved, 100, 75);
            require(movedTop.r < 100, "deformed vertices were ignored (quad still in the top half)");
            require(movedBottom.r > 120 && movedBottom.g < 40, "deformed quad is missing from the bottom half");

            // The same shape bent on the GPU: two joints whose weighted share is the
            // same metre down, behind an item with joints and vertices of its own.
            const std::vector<york::types::Vertex> resting = makeQuad().meshes.front().vertices;
            const std::vector<york::types::SkinVertex> influences(
                resting.size(), york::types::SkinVertex{{2, 0, 1, 0}, {0.25f, 0.0f, 0.75f, 0.0f}});
            const std::array joints{glm::mat4{7.0f}, glm::translate(glm::mat4{1.0f}, {0.0f, -0.6f, 0.0f}),
                                    glm::translate(glm::mat4{1.0f}, {0.0f, -2.2f, 0.0f})};
            const auto bind = std::make_shared<york::render::SkinBind>();
            bind->key = 901;
            bind->vertices = resting;
            bind->influences = influences;
            york::render::RenderItem posed = item;
            posed.skin = bind;
            posed.skinMatrices = joints;
            posed.skinBounds = {0.0f, 0.0f, 0.0f, 10.0f};
            york::render::RenderItem aside = posed;
            aside.worldTransform = glm::translate(glm::mat4{1.0f}, {500.0f, 0.0f, 0.0f});
            const auto worst = [](const auto &a, const auto &b) {
                int most = 0;
                for (uint32_t y = 0; y < 100; ++y)
                    for (uint32_t x = 0; x < 200; ++x) {
                        const Rgb p = texel(a, x, y), q = texel(b, x, y);
                        most = std::max({most, std::abs(p.r - q.r), std::abs(p.g - q.g), std::abs(p.b - q.b)});
                    }
                return most;
            };
            const std::array pair{aside, posed};
            skinnedFrame.items = pair;
            for (int i = 0; i < 3; ++i)
                engine.renderFrame(skinnedFrame);
            const auto bent = engine.captureViewport();
            std::cout << "skinned on the GPU: differs by " << worst(moved, bent) << '\n';
            require(worst(moved, bent) <= 2, "the GPU's skinning draws another picture than the CPU's");

            // All of its skin hidden: a new bind, and nothing of it is drawn.
            const auto covered = std::make_shared<york::render::SkinBind>(*bind);
            covered->key = 902;
            covered->hidden.assign(resting.size(), 1);
            posed.skin = covered;
            skinnedFrame.items = {&posed, 1};
            for (int i = 0; i < 3; ++i)
                engine.renderFrame(skinnedFrame);
            require(texel(engine.captureViewport(), 100, 75).r < 100, "hidden skin was drawn");

            for (int i = 0; i < 3; ++i)
                engine.renderFrame(frame);
            const auto restored = engine.captureViewport();
            require(texel(restored, 100, 25).r > 120 && texel(restored, 100, 75).r < 100,
                    "a static frame after a skinned one drew stale deformed vertices");
        }

        // A black vignette: the corners go darker, the centre does not; a
        // red one tints the corners red; blurred, the quad's hard edge in
        // the corner region softens (the red bleeds into the clear colour).
        {
            const york::render::ScreenVignette dark{.color = {0.0f, 0.0f, 0.0f}, .intensity = 1.0f,
                                                    .radius = 0.3f, .softness = 0.3f, .blur = 0.0f};
            york::render::RenderFrame darkened = frame;
            darkened.vignettes = {&dark, 1};
            for (int i = 0; i < 3; ++i)
                engine.renderFrame(darkened);
            const auto shaded = engine.captureViewport();
            const Rgb centre = texel(shaded, 100, 25);
            const Rgb shadedCorner = texel(shaded, 2, 2);
            std::cout << "vignette centre " << centre.r << ',' << centre.g << ',' << centre.b
                      << "  corner " << shadedCorner.r << ',' << shadedCorner.g << ',' << shadedCorner.b << '\n';
            require(shadedCorner.r < corner.r / 2 + 1 && shadedCorner.b < corner.b / 2 + 1,
                    "a full black vignette did not darken the corner");
            require(centre.r + 8 >= top.r, "the vignette darkened the centre of the screen");

            const york::render::ScreenVignette red{.color = {1.0f, 0.0f, 0.0f}, .intensity = 1.0f,
                                                   .radius = 0.3f, .softness = 0.3f, .blur = 0.0f};
            york::render::RenderFrame hurt = frame;
            hurt.vignettes = {&red, 1};
            for (int i = 0; i < 3; ++i)
                engine.renderFrame(hurt);
            const auto tinted = engine.captureViewport();
            const Rgb redCorner = texel(tinted, 2, 98);
            std::cout << "red vignette corner " << redCorner.r << ',' << redCorner.g << ',' << redCorner.b << '\n';
            require(redCorner.r > 200 && redCorner.g < 40, "a full red vignette did not tint the corner red");

            // Blur alone over the quad's lower edge (y = 50, where red meets
            // the clear colour): just below it picks up red it did not have.
            const york::render::ScreenVignette blurred{.color = {0.0f, 0.0f, 0.0f}, .intensity = 0.0f,
                                                       .radius = 0.0f, .softness = 0.01f, .blur = 1.0f};
            york::render::RenderFrame soft = frame;
            soft.vignettes = {&blurred, 1};
            for (int i = 0; i < 3; ++i)
                engine.renderFrame(soft);
            const auto blurredImage = engine.captureViewport();
            const Rgb below = texel(blurredImage, 100, 54);
            const Rgb belowSharp = texel(captured, 100, 54);
            std::cout << "blur below edge " << below.r << " (sharp " << belowSharp.r << ")\n";
            require(below.r > belowSharp.r + 10, "blur did not soften the quad's edge");
        }

        // The UI overlay, last over the scene: a rounded green fill (its
        // corner cut away), a texture uploaded once and drawn as glyph
        // coverage on later frames too, and a fill clipped by its scissor.
        {
            york::types::UiDrawData ui;
            ui.surfaceSize = {200.0f, 100.0f};
            ui.scale = 1.0f;
            const glm::ivec4 everything{0, 0, 200, 100};
            addUiQuad(ui, {20.0f, 60.0f}, {120.0f, 90.0f}, {0.0f, 1.0f, 0.0f, 1.0f},
                      york::types::UiMode::Fill, 12.0f, 0, everything);
            addUiQuad(ui, {150.0f, 60.0f}, {170.0f, 80.0f}, {0.0f, 0.0f, 1.0f, 1.0f},
                      york::types::UiMode::Glyph, 0.0f, 7, everything);
            addUiQuad(ui, {130.0f, 85.0f}, {190.0f, 95.0f}, {1.0f, 1.0f, 1.0f, 1.0f},
                      york::types::UiMode::Fill, 0.0f, 0, {130, 85, 30, 10});
            york::types::UiTextureUpload coverage;
            coverage.id = 7;
            coverage.width = coverage.height = 2;
            coverage.rgbaPixels.assign(16, 255);
            ui.uploads.push_back(coverage);

            york::render::RenderFrame withUi = frame;
            withUi.ui = &ui;
            engine.renderFrame(withUi);
            ui.uploads.clear();
            for (int i = 0; i < 2; ++i)
                engine.renderFrame(withUi);
            const auto drawn = engine.captureViewport();
            const Rgb fill = texel(drawn, 70, 75);
            const Rgb cutCorner = texel(drawn, 21, 61);
            const Rgb glyph = texel(drawn, 160, 70);
            const Rgb clippedIn = texel(drawn, 150, 90);
            const Rgb clippedOut = texel(drawn, 175, 90);
            const Rgb above = texel(drawn, 100, 25);
            std::cout << "ui fill " << fill.r << ',' << fill.g << ',' << fill.b
                      << "  corner " << cutCorner.r << ',' << cutCorner.g << ',' << cutCorner.b
                      << "  glyph " << glyph.r << ',' << glyph.g << ',' << glyph.b
                      << "  clipped " << clippedIn.g << '/' << clippedOut.g << '\n';
            require(fill.g > 200 && fill.r < 40 && fill.b < 40, "the UI fill did not draw green");
            require(cutCorner.g < 100, "the rounded corner was not cut away");
            require(glyph.b > 200 && glyph.r < 40 && glyph.g < 40, "the uploaded texture did not draw as coverage");
            require(clippedIn.g > 200 && clippedOut.g < 100, "a UI batch drew outside its scissor");
            require(above.r > 120 && above.g < 40, "the UI drew where it has no quads");

            // An empty UI leaves the scene alone.
            const york::types::UiDrawData nothing;
            york::render::RenderFrame emptyUi = frame;
            emptyUi.ui = &nothing;
            for (int i = 0; i < 2; ++i)
                engine.renderFrame(emptyUi);
            require(texel(engine.captureViewport(), 70, 75).g < 100, "an empty UI frame kept old quads");
        }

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

        // Anti-aliasing: the quad's lower edge lies at row 21.6 of 48, so
        // without AA row 21 is solid red. FXAA must soften it, TAA must settle
        // on the ~60% coverage the jitter samples; flat interior stays put.
        {
            const auto dump = [&](const char *label) {
                const auto image = engine.captureViewport();
                std::cout << label << " rows 18..25 red:";
                for (uint32_t y = 18; y < 26; ++y)
                    std::cout << ' ' << texel(image, 32, y).r;
                std::cout << '\n';
            };
            // White: FXAA works on luminance, and red on this grey-blue
            // background happens to have the same luma (no edge to find).
            const york::render::RenderItem white{.mesh = item.mesh, .color = {1.0f, 1.0f, 1.0f, 1.0f}};
            const auto withAa = [&](const york::render::AntiAliasing mode) {
                york::render::RenderFrame aa = frame;
                aa.items = {&white, 1};
                aa.post.antiAliasing = mode;
                return aa;
            };
            const york::render::RenderFrame off = withAa(york::render::AntiAliasing::None);
            for (int i = 0; i < 3; ++i)
                engine.renderFrame(off);
            dump("off");
            const Rgb offEdge = texel(engine.captureViewport(), 32, 21);
            const Rgb offInside = texel(engine.captureViewport(), 32, 12);

            const york::render::RenderFrame fxaa = withAa(york::render::AntiAliasing::FXAA);
            for (int i = 0; i < 3; ++i)
                engine.renderFrame(fxaa);
            dump("fxaa");
            const Rgb fxaaEdge = texel(engine.captureViewport(), 32, 21);
            const Rgb fxaaInside = texel(engine.captureViewport(), 32, 12);
            std::cout << "aa edge off " << offEdge.r << " fxaa " << fxaaEdge.r << '\n';
            const Rgb fxaaBelow = texel(engine.captureViewport(), 32, 22);
            require(std::abs(fxaaEdge.r - offEdge.r) + std::abs(fxaaBelow.r - 59) >= 8 ||
                        fxaaBelow.r > 59 + 8, "FXAA left the hard edge untouched");
            require(std::abs(fxaaInside.r - offInside.r) < 6, "FXAA changed a flat interior pixel");

            const york::render::RenderFrame taa = withAa(york::render::AntiAliasing::TAA);
            // The camera never moves, so the 16-sample jitter cycle repeats;
            // run a few cycles for the history to settle.
            for (int i = 0; i < 48; ++i)
                engine.renderFrame(taa);
            dump("taa");
            const Rgb taaEdge = texel(engine.captureViewport(), 32, 21);
            const Rgb taaInside = texel(engine.captureViewport(), 32, 12);
            std::cout << "aa edge taa " << taaEdge.r << " interior " << taaInside.r << " (off " << offInside.r << ")\n";
            require(taaEdge.r < offEdge.r - 8 && taaEdge.r > 20, "TAA did not resolve the edge to partial coverage");
            require(std::abs(taaInside.r - offInside.r) < 10, "TAA changed a flat interior pixel");

            // Turning it off again must return the exact original pixels.
            for (int i = 0; i < 3; ++i)
                engine.renderFrame(off);
            const Rgb backEdge = texel(engine.captureViewport(), 32, 21);
            require(backEdge.r == offEdge.r, "disabling AA did not restore the aliased edge");
        }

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
