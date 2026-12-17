#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <glm/gtc/matrix_transform.hpp>

#include "render/visual_engine.hxx"

// Renders the physically based sky, clouds and fog offscreen through a real
// camera and checks what the physics must produce: a blue zenith, a bright
// horizon, red sunsets, dark nights, white clouds and fog that hides distance.
// With YORK_CAPTURE_DIR set, every capture is also written there as a PPM.
namespace {
    constexpr int kSkip = 77;

    void require(const bool condition, const std::string &message) {
        if (!condition)
            throw std::runtime_error(message);
    }

    struct Rgb {
        int r, g, b;
        [[nodiscard]] int sum() const { return r + g + b; }
    };

    Rgb texel(const york::render::CapturedImage &image, const uint32_t x, const uint32_t y) {
        const size_t offset = (static_cast<size_t>(y) * image.extent.width + x) * 4;
        const auto *p = image.pixels.data() + offset;
        const bool bgra = image.format == vk::Format::eB8G8R8A8Srgb || image.format == vk::Format::eB8G8R8A8Unorm;
        return bgra ? Rgb{p[2], p[1], p[0]} : Rgb{p[0], p[1], p[2]};
    }

    std::string show(const Rgb c) {
        return std::to_string(c.r) + "," + std::to_string(c.g) + "," + std::to_string(c.b);
    }

    void save(const york::render::CapturedImage &image, const std::string &name) {
        const char *directory = std::getenv("YORK_CAPTURE_DIR");
        if (directory == nullptr)
            return;
        std::ofstream file{std::filesystem::path{directory} / (name + ".ppm"), std::ios::binary};
        file << "P6\n" << image.extent.width << ' ' << image.extent.height << "\n255\n";
        for (uint32_t y = 0; y < image.extent.height; ++y)
            for (uint32_t x = 0; x < image.extent.width; ++x) {
                const Rgb c = texel(image, x, y);
                file.put(static_cast<char>(c.r)).put(static_cast<char>(c.g)).put(static_cast<char>(c.b));
            }
    }

    york::types::MeshData quad(const glm::vec3 a, const glm::vec3 b, const glm::vec3 c, const glm::vec3 d) {
        using york::types::Vertex;
        const glm::vec3 normal = glm::normalize(glm::cross(b - a, d - a));
        const glm::vec4 tangent{glm::normalize(b - a), 1.0f};
        york::types::MeshData mesh;
        mesh.vertices = {Vertex{a, normal, {0, 0}, tangent}, Vertex{b, normal, {1, 0}, tangent},
                         Vertex{c, normal, {1, 1}, tangent}, Vertex{d, normal, {0, 1}, tangent}};
        mesh.indices = {0, 1, 2, 0, 2, 3};
        mesh.primitives = {{.firstIndex = 0, .indexCount = 6}};
        return mesh;
    }

    glm::vec3 fromElevation(const float elevationDegrees, const float azimuthDegrees) {
        const float e = glm::radians(elevationDegrees);
        const float a = glm::radians(azimuthDegrees);
        return glm::normalize(glm::vec3{std::cos(e) * std::cos(a), std::sin(e), std::cos(e) * std::sin(a)});
    }
}

int main() {
    try {
        york::render::VisualEngine engine{vk::Extent2D{256, 128}};
        try {
            engine.initialize();
        } catch (const std::exception &error) {
            std::cerr << "skipping, no Vulkan device: " << error.what() << '\n';
            return kSkip;
        }

        york::types::VisualAssetBundle bundle;
        bundle.meshes.push_back(quad({-3000, 0, 3000}, {3000, 0, 3000}, {3000, 0, -3000}, {-3000, 0, -3000}));
        // A wall straight ahead, 120 m away, for the fog.
        bundle.meshes.push_back(quad({120, 0, -30}, {120, 0, 30}, {120, 40, 30}, {120, 40, -30}));
        // Entirely behind the eye, but high enough to shade the ground in front.
        bundle.meshes.push_back(quad({-6, 3, 3}, {-2, 3, 3}, {-2, 3, -3}, {-6, 3, -3}));
        const auto handles = engine.loadSceneData(bundle);
        const std::vector<york::render::RenderItem> items{
            {.mesh = handles.meshes.at(0), .color = {0.35f, 0.33f, 0.3f, 1.0f}},
            {.mesh = handles.meshes.at(1), .color = {0.8f, 0.05f, 0.05f, 1.0f}},
        };

        constexpr uint32_t width = 256;
        constexpr uint32_t height = 128;
        engine.setViewportExtent(vk::Extent2D{width, height});
        // Eye height, looking along +X at the horizon.
        const glm::vec3 eye{0.0f, 1.7f, 0.0f};
        const york::render::RenderCamera camera{
            .view = glm::lookAtRH(eye, eye + glm::vec3{1, 0, 0}, glm::vec3{0, 1, 0}),
            .projection = glm::perspectiveRH_ZO(glm::radians(70.0f), 2.0f, 0.1f, 20000.0f),
        };

        const auto render = [&](york::render::SkySettings sky, const std::string &name) {
            york::types::Light sun;
            sun.directionToLight = sky.sunDirection;
            sun.intensity = sky.sunDirection.y > 0.0f ? sky.sunIlluminance : 0.0f;
            sun.castsShadows = true;
            sun.shadowRadius = 60.0f;
            sun.distance = 200.0f;
            york::render::RenderFrame frame{
                .camera = camera,
                .ambientColor = glm::vec3{0.0f},
                .items = items,
                .lights = {&sun, 1},
                .post = {.bloomIntensity = 0.0f},
                .sky = sky,
            };
            for (int i = 0; i < 3; ++i)
                engine.renderFrame(frame);
            auto image = engine.captureViewport();
            save(image, name);
            return image;
        };

        york::render::SkySettings day{.enabled = true};
        day.sunDirection = fromElevation(35.0f, 120.0f);
        const auto clear = render(day, "day");
        // The wall covers roughly columns 95-161; sky samples stay clear of it.
        const Rgb zenith = texel(clear, 30, 2);
        const Rgb horizon = texel(clear, 30, height / 2 - 4);
        const Rgb ground = texel(clear, width / 2, height - 4);
        std::cout << "day: zenith " << show(zenith) << "  horizon " << show(horizon) << "  ground " << show(ground) << '\n';
        require(zenith.b > zenith.r + 20 && zenith.b > zenith.g, "the daytime zenith is not blue");
        require(horizon.sum() > zenith.sum(), "the horizon is not brighter than the zenith");
        require(ground.sum() > 30, "the sunlit ground is black (sun or sky lighting missing)");

        // A large flat receiver has no occluders. At a grazing light angle
        // every ground pixel should agree with the same light without shadows.
        {
            york::render::SkySettings grazing = day;
            grazing.sunDirection = fromElevation(8.0f, 120.0f);
            york::types::Light light;
            light.directionToLight = grazing.sunDirection;
            light.intensity = grazing.sunIlluminance;
            light.castsShadows = true;
            light.shadowRadius = 60.0f;
            light.distance = 200.0f;
            york::render::RenderFrame frame{
                .camera = camera, .ambientColor = glm::vec3{0.0f},
                .items = {items.data(), 1}, .lights = {&light, 1},
                .post = {.bloomIntensity = 0.0f}, .sky = grazing,
            };
            for (int i = 0; i < 3; ++i) engine.renderFrame(frame);
            const auto shadowed = engine.captureViewport();
            save(shadowed, "ground_shadow_on");
            light.castsShadows = false;
            for (int i = 0; i < 3; ++i) engine.renderFrame(frame);
            const auto unshadowed = engine.captureViewport();
            save(unshadowed, "ground_shadow_off");
            int different = 0;
            int peak = 0;
            for (uint32_t y = height / 2 + 8; y < height; ++y)
                for (uint32_t x = 0; x < width; ++x) {
                    const int delta = std::abs(texel(shadowed, x, y).sum() - texel(unshadowed, x, y).sum());
                    peak = std::max(peak, delta);
                    different += delta > 6;
                }
            std::cout << "flat receiver shadow error: pixels " << different << ", peak RGB sum " << peak << '\n';
            require(different == 0, "unoccluded ground contains false shadow bands");
        }

        {
            york::render::SkySettings sky = day;
            sky.sunDirection = fromElevation(10.0f, 180.0f);
            york::types::Light light;
            light.directionToLight = sky.sunDirection;
            light.intensity = sky.sunIlluminance;
            light.castsShadows = true;
            light.shadowRadius = 60.0f;
            light.distance = 200.0f;
            const std::array casters{items.front(), york::render::RenderItem{
                .mesh = handles.meshes.at(2), .color = {0.9f, 0.1f, 0.9f, 1.0f},
            }};
            york::render::RenderFrame frame{
                .camera = camera, .ambientColor = glm::vec3{0.0f},
                .items = {casters.data(), 1}, .lights = {&light, 1},
                .post = {.bloomIntensity = 0.0f}, .sky = sky,
            };
            for (int i = 0; i < 4; ++i) engine.renderFrame(frame);
            const auto empty = engine.captureViewport();
            save(empty, "offscreen_caster_absent");
            frame.items = casters;
            for (int i = 0; i < 4; ++i) engine.renderFrame(frame);
            const auto cast = engine.captureViewport();
            save(cast, "offscreen_caster_present");
            int darker = 0;
            for (uint32_t y = height / 2 + 2; y < height; ++y)
                for (uint32_t x = 0; x < width; ++x)
                    darker += texel(empty, x, y).sum() - texel(cast, x, y).sum() > 18;
            std::cout << "offscreen caster darkened pixels " << darker << '\n';
            require(darker > 30, "offscreen caster lost its visible shadow");
        }

        // Sky light alone (sun below the horizon of the shading, not of
        // the sky): the ground must still be lit by the sky's irradiance.
        {
            york::types::Light none;
            none.intensity = 0.0f;
            york::render::RenderFrame frame{
                .camera = camera, .ambientColor = glm::vec3{0.0f}, .items = items, .lights = {&none, 1},
                .post = {.bloomIntensity = 0.0f}, .sky = day,
            };
            for (int i = 0; i < 3; ++i)
                engine.renderFrame(frame);
            const auto skyLit = engine.captureViewport();
            save(skyLit, "sky_light_only");
            const Rgb shade = texel(skyLit, width / 2, height - 4);
            std::cout << "ground lit by the sky alone " << show(shade) << '\n';
            require(shade.sum() > 30, "the sky does not light the ground (image lighting)");
        }

        york::render::SkySettings sunset = day;
        // Low sun straight ahead: the air it shines through reddens it.
        sunset.sunDirection = fromElevation(1.5f, 0.0f);
        const auto evening = render(sunset, "sunset");
        const Rgb glow = texel(evening, 200, height / 2 - 6);
        std::cout << "sunset glow " << show(glow) << '\n';
        require(glow.r > glow.b, "the sky around a setting sun is not warm");

        york::render::SkySettings night = day;
        night.sunDirection = fromElevation(-30.0f, 120.0f);
        night.moonDirection = fromElevation(40.0f, 10.0f);
        night.starIntensity = 1.0f;
        const auto dark = render(night, "night");
        const Rgb nightZenith = texel(dark, 30, 2);
        std::cout << "night zenith " << show(nightZenith) << '\n';
        require(nightZenith.sum() < zenith.sum() / 4, "the night sky is not dark");
        int stars = 0;
        for (uint32_t y = 0; y < height / 3; ++y)
            for (uint32_t x = 0; x < width; ++x)
                if (texel(dark, x, y).sum() > nightZenith.sum() + 60) ++stars;
        std::cout << "stars " << stars << '\n';
        require(stars > 3, "no stars in the night sky");

        york::render::SkySettings cloudy = day;
        cloudy.clouds = true;
        cloudy.cloudCover = 0.85f;
        cloudy.cloudDensity = 1.0f;
        const auto overcast = render(cloudy, "clouds");
        long clearSaturation = 0, cloudySaturation = 0;
        for (uint32_t y = 2; y < height / 2 - 6; y += 3)
            for (uint32_t x = 0; x < width; x += 3) {
                const Rgb a = texel(clear, x, y);
                const Rgb b = texel(overcast, x, y);
                clearSaturation += a.b - a.r;
                cloudySaturation += b.b - b.r;
            }
        std::cout << "blue-minus-red: clear " << clearSaturation << "  cloudy " << cloudySaturation << '\n';
        require(cloudySaturation < clearSaturation * 3 / 4, "clouds did not whiten the sky");

        // Instanced: a grid of 400 pillars from one mesh in one batch, lit,
        // swaying in the wind and casting shadows.
        {
            york::types::VisualAssetBundle pillarBundle;
            pillarBundle.meshes.push_back(quad({-0.3f, 0, 0}, {0.3f, 0, 0}, {0.3f, 3, 0}, {-0.3f, 3, 0}));
            const auto pillar = engine.loadSceneData(pillarBundle).meshes.at(0);
            std::vector<glm::mat4> transforms;
            for (int x = 0; x < 20; ++x)
                for (int z = 0; z < 20; ++z)
                    transforms.push_back(glm::translate(glm::mat4{1.0f}, glm::vec3{8.0f + x * 2.0f, 0.0f, -19.0f + z * 2.0f}) *
                                         glm::rotate(glm::mat4{1.0f}, glm::radians(-90.0f), glm::vec3{0, 1, 0}));
            const york::render::InstanceBatch batch{.mesh = pillar, .transforms = transforms,
                                                    .color = {0.2f, 0.6f, 0.2f, 1.0f}, .windSway = 0.05f, .plantHeight = 3.0f};
            york::types::Light sun;
            sun.directionToLight = day.sunDirection;
            sun.intensity = day.sunIlluminance;
            sun.castsShadows = true;
            sun.shadowRadius = 60.0f;
            sun.distance = 200.0f;
            york::render::SkySettings windy = day;
            windy.wind = {6.0f, 0.0f, 0.0f};
            york::render::RenderFrame frame{
                .camera = camera, .ambientColor = glm::vec3{0.0f}, .items = items, .instanced = {&batch, 1},
                .lights = {&sun, 1}, .post = {.bloomIntensity = 0.0f}, .sky = windy,
            };
            for (int i = 0; i < 3; ++i)
                engine.renderFrame(frame);
            const auto grove = engine.captureViewport();
            save(grove, "instanced");
            int green = 0;
            for (uint32_t y = 0; y < height; ++y)
                for (uint32_t x = 0; x < width; ++x) {
                    const Rgb c = texel(grove, x, y);
                    if (c.g > c.r + 25 && c.g > c.b + 25) ++green;
                }
            std::cout << "instanced green pixels " << green << '\n';
            require(green > 500, "the instanced pillars were not drawn");

            // Compare the optimized instanced shadow path with individual
            // draws of the same rigid geometry, including off-cascade copies.
            windy.wind = {0.0f, 0.0f, 0.0f};
            frame.sky = windy;
            transforms.push_back(glm::translate(glm::mat4{1.0f}, glm::vec3{10000.0f, 0.0f, 10000.0f}));
            york::render::InstanceBatch rigid = batch;
            rigid.transforms = transforms;
            rigid.windSway = 0.0f;
            frame.instanced = {&rigid, 1};
            for (int i = 0; i < 3; ++i)
                engine.renderFrame(frame);
            const auto instanced = engine.captureViewport();

            std::vector<york::render::RenderItem> individual = items;
            for (const glm::mat4 &transform : transforms)
                individual.push_back({.mesh = pillar, .worldTransform = transform, .color = rigid.color});
            frame.items = individual;
            frame.instanced = {};
            for (int i = 0; i < 3; ++i)
                engine.renderFrame(frame);
            const auto reference = engine.captureViewport();
            int different = 0;
            for (uint32_t y = 0; y < height; ++y)
                for (uint32_t x = 0; x < width; ++x) {
                    const Rgb a = texel(instanced, x, y), b = texel(reference, x, y);
                    if (std::abs(a.r - b.r) > 3 || std::abs(a.g - b.g) > 3 || std::abs(a.b - b.b) > 3)
                        ++different;
                }
            std::cout << "instanced vs individual pixels different " << different << '\n';
            require(different < 30, "instanced shadows differ from individual draws");
        }

        // Looking up into the clouds, for the eye (no assertion on shapes).
        {
            york::render::RenderFrame frame{
                .camera = {.view = glm::lookAtRH(eye, eye + glm::normalize(glm::vec3{1, 0.7f, 0.3f}), glm::vec3{0, 1, 0}),
                           .projection = camera.projection},
                .ambientColor = glm::vec3{0.0f}, .items = items, .post = {.bloomIntensity = 0.04f}, .sky = cloudy,
            };
            york::render::SkySettings scattered = cloudy;
            scattered.cloudCover = 0.5f;
            frame.sky = scattered;
            for (int i = 0; i < 3; ++i)
                engine.renderFrame(frame);
            save(engine.captureViewport(), "clouds_up");
        }

        const Rgb wallClear = texel(clear, width / 2, height / 2 - 12);
        york::render::SkySettings foggy = day;
        foggy.fogDensity = 0.02f;
        foggy.fogHeightFalloff = 0.02f;
        const auto misty = render(foggy, "fog");
        const Rgb wallFog = texel(misty, width / 2, height / 2 - 12);
        std::cout << "wall: clear " << show(wallClear) << "  fog " << show(wallFog) << '\n';
        require(wallClear.r > wallClear.g + 40, "the red wall is not visible without fog");
        require(wallFog.r - wallFog.g < (wallClear.r - wallClear.g) / 2, "fog does not hide the distant wall");
        std::cout << "atmosphere ok\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
