// Two things that need the renderer whole: parts that move by themselves
// blur along their own motion (and nothing else does), and a spot light's
// shadow follows its casters, kept scenery and moving parts alike.
#include <cmath>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <glm/gtc/matrix_transform.hpp>

#include "render/visual_engine.hxx"

namespace {
    using namespace york;
    constexpr uint32_t width = 640, height = 360;

    types::MeshData quad(glm::vec3 a, glm::vec3 b, glm::vec3 c, glm::vec3 d) {
        const glm::vec3 normal = glm::normalize(glm::cross(b - a, d - a));
        const glm::vec4 tangent{glm::normalize(b - a), 1.0f};
        types::MeshData mesh;
        mesh.vertices = {{a, normal, {0, 0}, tangent}, {b, normal, {1, 0}, tangent},
                         {c, normal, {1, 1}, tangent}, {d, normal, {0, 1}, tangent}};
        mesh.indices = {0, 1, 2, 0, 2, 3};
        mesh.primitives = {{.firstIndex = 0, .indexCount = 6}};
        return mesh;
    }

    void check(const bool ok, const std::string &what) {
        if (!ok)
            throw std::runtime_error(what);
    }

    int level(const render::CapturedImage &image, const int x, const int y) {
        return image.pixels[(static_cast<std::size_t>(y) * image.extent.width + static_cast<std::size_t>(x)) * 4 + 1];
    }

    // Columns of row `y` in [from, to) that are neither the dark part nor
    // the bright wall behind it: how wide its edges are.
    int soft(const render::CapturedImage &image, const int y, const int from, const int to) {
        int lo = 255, hi = 0;
        for (int x = from; x < to; ++x) {
            lo = std::min(lo, level(image, x, y));
            hi = std::max(hi, level(image, x, y));
        }
        int count = 0;
        for (int x = from; x < to; ++x) {
            const int v = level(image, x, y);
            count += v > lo + (hi - lo) / 8 && v < hi - (hi - lo) / 8;
        }
        return count;
    }
}

int main() {
    try {
        render::VisualEngine engine{vk::Extent2D{width, height}};
        try {
            engine.initialize();
        } catch (const std::exception &e) {
            std::cerr << "MotionLampTest has no Vulkan device: " << e.what() << '\n';
            return 77;
        }
        engine.setViewportExtent(vk::Extent2D{width, height});
        types::VisualAssetBundle bundle;
        bundle.meshes.push_back(quad({-20, 0, 20}, {20, 0, 20}, {20, 0, -20}, {-20, 0, -20}));  // floor
        bundle.meshes.push_back(quad({-20, 0, -8}, {20, 0, -8}, {20, 20, -8}, {-20, 20, -8}));  // wall
        bundle.meshes.push_back(quad({-0.4f, 0, 0}, {0.4f, 0, 0}, {0.4f, 1.6f, 0}, {-0.4f, 1.6f, 0})); // post
        bundle.meshes.push_back(quad({-0.5f, 0, 0.5f}, {0.5f, 0, 0.5f}, {0.5f, 0, -0.5f}, {-0.5f, 0, -0.5f})); // plate
        const auto handles = engine.loadSceneData(bundle);

        const auto at = [](const float x, const float y, const float z) {
            return glm::translate(glm::mat4{1.0f}, {x, y, z});
        };
        types::Light light;
        light.directionToLight = {0.0f, 0.3f, 1.0f};
        light.intensity = 3.0f;
        const auto camera = [](const glm::vec3 eye, const glm::vec3 to) {
            return render::RenderCamera{
                .view = glm::lookAtRH(eye, to, glm::vec3{0, 1, 0}),
                .projection = glm::perspectiveRH_ZO(glm::radians(60.0f), static_cast<float>(width) / height, 0.1f, 100.0f)};
        };

        // ---- Motion: one post runs to the right, one stands still.
        std::vector<render::RenderItem> items{
            {.mesh = handles.meshes[1], .color = {0.9f, 0.9f, 0.9f, 1}, .motionKey = 1},
            {.mesh = handles.meshes[2], .color = {0.02f, 0.02f, 0.02f, 1}, .motionKey = 2},
            {.mesh = handles.meshes[2], .worldTransform = at(-2.0f, 0, 0), .color = {0.02f, 0.02f, 0.02f, 1}, .motionKey = 3},
        };
        const auto run = [&](const float shutter, const float step) {
            render::RenderFrame frame{.camera = camera({0, 1, 6}, {0, 1, 0}), .items = items, .lights = {&light, 1},
                                      .post = {.bloomIntensity = 0.0f, .motionBlur = shutter}};
            engine.invalidateTemporalHistory();
            for (int i = 0; i < 6; ++i) {
                items[1].worldTransform = at(1.0f + step * static_cast<float>(i - 5), 0, 0);
                engine.renderFrame(frame);
            }
            return engine.captureViewport();
        };
        const auto sharp = run(0.0f, 0.25f);
        const auto blurred = run(1.0f, 0.25f);
        const auto resting = run(1.0f, 0.0f);
        const int row = height / 2, middle = width / 2 - 20;
        std::cout << "edge columns: moving " << soft(sharp, row, middle, width) << " -> "
                  << soft(blurred, row, middle, width) << ", still " << soft(sharp, row, 0, middle) << " -> "
                  << soft(blurred, row, 0, middle) << ", at rest " << soft(resting, row, middle, width) << '\n';
        check(soft(blurred, row, middle, width) >= soft(sharp, row, middle, width) + 8, "a moving part did not blur");
        check(soft(blurred, row, 0, middle) <= soft(sharp, row, 0, middle) + 1, "a still part blurred with the moving one");
        check(soft(resting, row, middle, width) <= soft(sharp, row, middle, width) + 1, "a part at rest blurred");

        // ---- Lamp: a plate between a spot light and the floor.
        types::Light lamp;
        lamp.type = types::LightType::Spot;
        lamp.position = {0.0f, 5.0f, 0.0f};
        lamp.spotDirection = {0.0f, -1.0f, 0.0f};
        lamp.range = 20.0f;
        lamp.intensity = 60.0f;
        lamp.innerConeCos = std::cos(glm::radians(50.0f));
        lamp.outerConeCos = std::cos(glm::radians(60.0f));
        for (const bool kept : {false, true}) {
            std::vector<render::RenderItem> stage{
                {.mesh = handles.meshes[0], .stableSpatialBounds = true},
                {.mesh = handles.meshes[3], .worldTransform = at(0, 1.5f, 0), .stableSpatialBounds = kept},
            };
            // Looking down past the plate at the floor on either side of x = 0.
            render::RenderFrame frame{.camera = camera({0, 2.6f, 5.5f}, {0, 0, 0}), .ambientColor = glm::vec3{0.0f}, .items = stage, .lights = {&lamp, 1},
                                      .post = {.bloomIntensity = 0.0f}, .spatialRevision = 1};
            const auto shadowed = [&](const bool casts, const float x) {
                lamp.castsShadows = casts;
                stage[1].worldTransform = at(x, 1.5f, 0);
                ++frame.spatialRevision;
                for (int i = 0; i < 3; ++i)
                    engine.renderFrame(frame);
                return engine.captureViewport();
            };
            // The plate's shadow lies on the floor straight below it.
            const auto floorLevel = [&](const render::CapturedImage &image, const float x) {
                const glm::vec4 clip = frame.camera.projection * frame.camera.view * glm::vec4{x, 0, 0, 1};
                return level(image, static_cast<int>((clip.x / clip.w * 0.5f + 0.5f) * width),
                             static_cast<int>((0.5f - clip.y / clip.w * 0.5f) * height));
            };
            const auto none = shadowed(false, 0.0f), centre = shadowed(true, 0.0f), aside = shadowed(true, 2.0f);
            const std::string who = kept ? "kept scenery" : "a moving part";
            std::cout << who << ": floor under the lamp " << floorLevel(none, 0) << " unshadowed, "
                      << floorLevel(centre, 0) << " shadowed, " << floorLevel(aside, 0) << " with it moved aside\n";
            check(floorLevel(none, 0) > 60, "the lamp does not light the floor");
            check(floorLevel(centre, 0) * 3 < floorLevel(none, 0), who + " casts no lamp shadow");
            check(std::abs(floorLevel(aside, 0) - floorLevel(none, 0)) < 12, who + " left its lamp shadow behind");
            // An open patch must not shadow itself.
            check(std::abs(floorLevel(centre, -2.0f) - floorLevel(none, -2.0f)) < 6, "the lit floor shadows itself");
        }
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "MotionLampTest failed: " << e.what() << '\n';
        return 1;
    }
}
