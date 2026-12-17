#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <glm/gtc/matrix_transform.hpp>

#include "render/visual_engine.hxx"

namespace {
    using namespace york;
    constexpr uint32_t width = 1920, height = 1080;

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
}

int main(int argc, char **argv) {
    using namespace york;
    try {
        const int count = argc > 1 ? std::stoi(argv[1]) : 2000;
        if (count < 128 || count > 1000000) throw std::invalid_argument("item count must be in [128,1000000]");
        render::VisualEngine engine{vk::Extent2D{width, height}};
        try {
            engine.initialize();
        } catch (const std::exception &e) {
            std::cerr << "SceneVisibilityTest has no Vulkan device: " << e.what() << '\n';
            return 77;
        }
        engine.setViewportExtent(vk::Extent2D{width, height});
        types::VisualAssetBundle bundle;
        bundle.meshes.push_back(quad({-3000, 0, 3000}, {3000, 0, 3000}, {3000, 0, -3000}, {-3000, 0, -3000}));
        bundle.meshes.push_back(quad({120, 0, -30}, {120, 0, 30}, {120, 40, 30}, {120, 40, -30}));
        bundle.meshes.push_back(quad({-6, 3, 3}, {-2, 3, 3}, {-2, 3, -3}, {-6, 3, -3}));
        bundle.meshes.push_back(quad({0, 0, -0.32f}, {0, 0, 0.32f}, {0, 0.95f, 0.32f}, {0, 0.95f, -0.32f}));
        const auto handles = engine.loadSceneData(bundle);
        std::vector<render::RenderItem> items{
            {.mesh = handles.meshes[0], .color = {0.35f, 0.33f, 0.3f, 1}},
            {.mesh = handles.meshes[1], .color = {0.8f, 0.05f, 0.05f, 1}},
        };
        for (int z = -8; z < 8; ++z)
            for (int x = 0; x < 9; ++x)
                items.push_back({.mesh = handles.meshes[3],
                    .worldTransform = glm::translate(glm::mat4{1}, {5.0f + x * 1.4f, 0.0f, z * 1.08f}),
                    .color = {0.22f, 0.52f, 0.64f, 1}, .stableSpatialBounds = true});
        // The light can see this caster even though the camera cannot.
        const auto caster = items.size();
        items.push_back({.mesh = handles.meshes[2], .stableSpatialBounds = true});
        for (int i = 0; i < count; ++i)
            items.push_back({.mesh = handles.meshes[3],
                .worldTransform = glm::translate(glm::mat4{1}, {-800.0f - (i % 500) * 2.0f, 0.0f, (i / 500) * 2.0f}),
                .color = {0.72f, 0.12f, 0.09f, 1}, .stableSpatialBounds = true});
        const glm::vec3 eye{0, 1.7f, 0};
        types::Light sun;
        sun.directionToLight = glm::normalize(glm::vec3{0.5f, 0.8f, 0.3f});
        sun.castsShadows = true;
        sun.shadowRadius = 60;
        sun.distance = 200;
        render::RenderFrame frame{
            .camera = {.view = glm::lookAtRH(eye, eye + glm::vec3{1, 0, 0}, glm::vec3{0, 1, 0}),
                       .projection = glm::perspectiveRH_ZO(glm::radians(70.0f),
                                     static_cast<float>(width) / height, 0.1f, 20000.0f)},
            .ambientColor = {0.15f, 0.15f, 0.15f}, .items = items,
            .lights = {&sun, 1}, .post = {.bloomIntensity = 0.0f},
            .sky = {.enabled = true}, .indexedScenePrefix = items.size(), .spatialRevision = 1,
        };
        const auto renderFrames = [&](int n) { for (int i = 0; i < n; ++i) engine.renderFrame(frame); };
        if (argc > 2 && std::string{argv[2]} == "time") {
            using Clock = std::chrono::steady_clock;
            renderFrames(64);
            const auto start = Clock::now();
            int frames = 0;
            do { engine.renderFrame(frame); ++frames; } while (Clock::now() - start < std::chrono::seconds(3));
            const auto ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            std::cout << "outside=" << count << " frames=" << frames << " sustained_ms=" << ms / frames << '\n';
            return 0;
        }
        // Fixed phase captures: 32+ frames repopulate all atlas quadrants;
        // 64 also normalizes the noise sequence in the SSR pass.
        const auto capture = [&](uint64_t revision) {
            frame.spatialRevision = revision;
            renderFrames(64);
            return engine.captureViewport().pixels;
        };
        // Use a shallow light from behind the camera so this is a
        // positive control, not equality of two unshadowed frames.
        sun.directionToLight = glm::normalize(glm::vec3{-0.94f, 0.34f, 0.0f});
        const auto source = capture(0);
        if (source != capture(1))
            throw std::runtime_error("indexed scene differed before any motion");
        items.back().worldTransform = glm::translate(glm::mat4{1}, {3.5f, 0.0f, 0.0f});
        const auto indexedMoved = capture(2);
        const auto moved = capture(0);
        if (source == moved || moved != indexedMoved)
            throw std::runtime_error("moved caster/prop did not invalidate indexed bounds");
        if (capture(2) != moved)
            throw std::runtime_error("rebuilt index changed the moved scene");
        items[caster].visible = false;
        // A mutable item may move in/out of the working atlas without
        // touching the static epoch. Changing a stable caster advances it.
        const auto indexedNoCaster = capture(3);
        const auto noCaster = capture(0);
        if (moved == noCaster || noCaster != indexedNoCaster)
            throw std::runtime_error("off-camera caster vanished or live visibility toggle was lost");
        if (capture(3) != noCaster)
            throw std::runtime_error("stable occluder removal did not refresh shadow base");
        items[1].worldTransform = glm::translate(glm::mat4{1}, {-114, 0, 0});
        const auto dynamic = capture(3);
        if (dynamic == noCaster || dynamic != capture(0))
            throw std::runtime_error("moving object changed the live/seeded composition");
        if (capture(3) != dynamic)
            throw std::runtime_error("rebuilt cache did not preserve the moving object");
        sun.directionToLight = glm::normalize(glm::vec3{-0.8f, 0.45f, 0.3f});
        const auto relit = capture(3);
        if (relit == dynamic || relit != capture(0))
            throw std::runtime_error("light-direction change did not refresh cached cascade depth");
        std::cout << "scene visibility: identical reference, move, and off-camera caster controls\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
