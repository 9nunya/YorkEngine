#include <algorithm>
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

#include "platform/window.hxx"
#include "render/visual_engine.hxx"

// Renders fixed sets of liquid particles offscreen through the fluid renderer
// and checks what the liquid surface must look like:
//   - a single-file stream is a thin filament, not a string of beads
//   - a fast drop on its own is drawn swept along its motion for the
//     shutter time (2r + |v| t long); a slow one stays round
//   - clear water refracts a checkerboard behind it by Snell's law over its
//     depth: a 2 mm film barely moves it, 5 cm visibly more, but bounded
//   - the silhouette of a blob is never brighter than its interior or what
//     is around it (no white rim), near and far
//   - fog lands on the liquid at the liquid's own distance (the composite
//     runs before the fog and writes the scene depth)
//   - a liquid that casts shadows darkens the floor under it
// With YORK_CAPTURE_DIR set, every capture is also written there as a PPM.
namespace {
    constexpr int kSkip = 77;
    constexpr uint32_t kWidth = 256;
    constexpr uint32_t kHeight = 256;

    void require(const bool condition, const std::string &message) {
        if (!condition)
            throw std::runtime_error(message);
    }

    struct Rgb {
        int r, g, b;
        [[nodiscard]] float luminance() const { return 0.2126f * r + 0.7152f * g + 0.0722f * b; }
        // Brightness as the largest channel: a white rim stands out in it on a
        // liquid of any colour, where luminance would rank grey above red.
        [[nodiscard]] int value() const { return std::max({r, g, b}); }
        [[nodiscard]] int distance(const Rgb other) const {
            return std::abs(r - other.r) + std::abs(g - other.g) + std::abs(b - other.b);
        }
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

    // A checkerboard of `size` metre squares (the dark ones; a light board
    // goes behind) in the plane z = `z`, `extent` metres either side of 0.
    york::types::MeshData checkers(const float z, const float extent, const float size) {
        york::types::MeshData mesh;
        const int n = static_cast<int>(std::round(extent / size));
        for (int y = -n; y < n; ++y)
            for (int x = -n; x < n; ++x) {
                if (((x + y) & 1) == 0)
                    continue;
                const float x0 = static_cast<float>(x) * size, y0 = static_cast<float>(y) * size;
                const york::types::MeshData square =
                    quad({x0, y0, z}, {x0 + size, y0, z}, {x0 + size, y0 + size, z}, {x0, y0 + size, z});
                const auto base = static_cast<uint32_t>(mesh.vertices.size());
                mesh.vertices.insert(mesh.vertices.end(), square.vertices.begin(), square.vertices.end());
                for (const uint32_t index : square.indices)
                    mesh.indices.push_back(base + index);
            }
        mesh.primitives = {{.firstIndex = 0, .indexCount = static_cast<uint32_t>(mesh.indices.size())}};
        return mesh;
    }

    // How far (pixels) the liquid moved what is behind it: block matching
    // (normalized cross-correlation, 9x9 windows, +-10 pixels) of the image
    // with the liquid against the one without, at every textured window
    // fully inside the liquid. Returns the largest shift found.
    float largestShift(const york::render::CapturedImage &with, const york::render::CapturedImage &without,
                       const std::vector<uint8_t> &mask, int &windows) {
        constexpr int kHalf = 4;
        constexpr int kSearch = 10;
        const auto grey = [](const york::render::CapturedImage &image, const int x, const int y) {
            return static_cast<float>(texel(image, static_cast<uint32_t>(x), static_cast<uint32_t>(y)).luminance());
        };
        const auto inside = [&](const int x, const int y) {
            for (int dy = -kHalf - 1; dy <= kHalf + 1; ++dy)
                for (int dx = -kHalf - 1; dx <= kHalf + 1; ++dx)
                    if (mask[(y + dy) * kWidth + (x + dx)] == 0)
                        return false;
            return true;
        };
        float largest = 0.0f;
        windows = 0;
        const int margin = kHalf + kSearch + 2;
        for (int y = margin; y < static_cast<int>(kHeight) - margin; y += 3)
            for (int x = margin; x < static_cast<int>(kWidth) - margin; x += 3) {
                if (!inside(x, y))
                    continue;
                // The liquid's window, normalized.
                std::vector<float> a;
                float mean = 0.0f;
                for (int dy = -kHalf; dy <= kHalf; ++dy)
                    for (int dx = -kHalf; dx <= kHalf; ++dx)
                        a.push_back(grey(with, x + dx, y + dy));
                for (const float v : a)
                    mean += v;
                mean /= static_cast<float>(a.size());
                float norm = 0.0f;
                for (float &v : a) {
                    v -= mean;
                    norm += v * v;
                }
                // Only windows that see an edge of the board can be matched.
                if (norm < static_cast<float>(a.size()) * 100.0f)
                    continue;
                float best = -2.0f;
                glm::ivec2 shift{0};
                for (int sy = -kSearch; sy <= kSearch; ++sy)
                    for (int sx = -kSearch; sx <= kSearch; ++sx) {
                        float bMean = 0.0f;
                        std::vector<float> b;
                        for (int dy = -kHalf; dy <= kHalf; ++dy)
                            for (int dx = -kHalf; dx <= kHalf; ++dx)
                                b.push_back(grey(without, x + sx + dx, y + sy + dy));
                        for (const float v : b)
                            bMean += v;
                        bMean /= static_cast<float>(b.size());
                        float dot = 0.0f, bNorm = 0.0f;
                        for (size_t k = 0; k < b.size(); ++k) {
                            const float v = b[k] - bMean;
                            dot += a[k] * v;
                            bNorm += v * v;
                        }
                        const float score = dot / std::sqrt(norm * bNorm + 1.0e-6f);
                        // Ties go to the smaller shift.
                        if (score > best + 1.0e-4f ||
                            (score > best - 1.0e-4f && sx * sx + sy * sy < shift.x * shift.x + shift.y * shift.y)) {
                            best = std::max(best, score);
                            shift = {sx, sy};
                        }
                    }
                if (best < 0.6f)
                    continue;
                ++windows;
                largest = std::max(largest, std::sqrt(static_cast<float>(shift.x * shift.x + shift.y * shift.y)));
            }
        return largest;
    }

    // Drops packed on a grid inside a ball of `extent` metres round `centre`.
    std::vector<york::render::FluidParticle> blob(const glm::vec3 centre, const float extent, const float radius) {
        std::vector<york::render::FluidParticle> particles;
        const float spacing = radius * 1.25f;
        const int n = static_cast<int>(std::ceil(extent / spacing));
        for (int x = -n; x <= n; ++x)
            for (int y = -n; y <= n; ++y)
                for (int z = -n; z <= n; ++z) {
                    const glm::vec3 offset = glm::vec3{x, y, z} * spacing;
                    if (glm::length(offset) <= extent)
                        particles.push_back({glm::vec4{centre + offset, radius}, glm::vec4{0.0f}});
                }
        return particles;
    }

    // Blood (the Human preset's look).
    york::render::FluidDraw blood(const std::vector<york::render::FluidParticle> &particles) {
        york::render::FluidDraw draw;
        draw.particles = particles;
        draw.absorption = {30.0f, 600.0f, 600.0f};
        draw.albedo = {0.07f, 0.004f, 0.005f};
        draw.scattering = 220.0f;
        draw.roughness = 0.08f;
        draw.reflectance = 0.025f;
        draw.ior = 1.35f;
        draw.smoothing = 3.0f;
        return draw;
    }

    // Which pixels the liquid changed (against the same frame without it).
    std::vector<uint8_t> liquidMask(const york::render::CapturedImage &with, const york::render::CapturedImage &without) {
        std::vector<uint8_t> mask(static_cast<size_t>(kWidth) * kHeight, 0);
        for (uint32_t y = 0; y < kHeight; ++y)
            for (uint32_t x = 0; x < kWidth; ++x)
                mask[y * kWidth + x] = texel(with, x, y).distance(texel(without, x, y)) > 12 ? 1 : 0;
        return mask;
    }

    struct Box {
        int minX{static_cast<int>(kWidth)}, minY{static_cast<int>(kHeight)}, maxX{-1}, maxY{-1};
        int count{0};
    };

    Box bounds(const std::vector<uint8_t> &mask) {
        Box box;
        for (int y = 0; y < static_cast<int>(kHeight); ++y)
            for (int x = 0; x < static_cast<int>(kWidth); ++x)
                if (mask[y * kWidth + x] != 0) {
                    box.minX = std::min(box.minX, x);
                    box.maxX = std::max(box.maxX, x);
                    box.minY = std::min(box.minY, y);
                    box.maxY = std::max(box.maxY, y);
                    ++box.count;
                }
        return box;
    }

    // The brightest liquid pixel on its silhouette (a 4-neighbour without
    // liquid) against the body of the liquid: the 75th percentile of all its
    // pixels, so one specular glint cannot excuse a bright outline.
    // Brightness is value(); call it on a near-black background. A clear
    // liquid has no body to compare with (it barely changes the background),
    // so it gets a fixed `ceiling` instead: no white outline.
    void checkNoRim(const york::render::CapturedImage &with, const york::render::CapturedImage &without,
                    const std::string &what, const float ceiling = 0.0f) {
        const std::vector<uint8_t> mask = liquidMask(with, without);
        const auto at = [&](const int x, const int y) {
            return x >= 0 && y >= 0 && x < static_cast<int>(kWidth) && y < static_cast<int>(kHeight) &&
                   mask[y * kWidth + x] != 0;
        };
        float silhouette = 0.0f;
        int edgeCount = 0;
        std::vector<float> body;
        for (int y = 0; y < static_cast<int>(kHeight); ++y)
            for (int x = 0; x < static_cast<int>(kWidth); ++x) {
                if (!at(x, y))
                    continue;
                const float l = static_cast<float>(texel(with, x, y).value());
                body.push_back(l);
                if (!at(x + 1, y) || !at(x - 1, y) || !at(x, y + 1) || !at(x, y - 1)) {
                    silhouette = std::max(silhouette, l);
                    ++edgeCount;
                }
            }
        require(edgeCount > 0, what + ": the liquid was not drawn");
        std::sort(body.begin(), body.end());
        const float typical = body[body.size() * 3 / 4];
        const float limit = ceiling > 0.0f ? ceiling : typical * 1.3f + 12.0f;
        std::cout << what << ": " << edgeCount << " silhouette pixels, brightest " << silhouette
                  << " (75th percentile of the liquid " << typical << ", limit " << limit << ")\n";
        require(silhouette <= limit, what + ": the silhouette is a bright rim");
    }
}

int main() {
    try {
        york::render::VisualEngine engine{vk::Extent2D{kWidth, kHeight}};
        try {
            engine.initialize();
        } catch (const std::exception &error) {
            std::cerr << "skipping, no Vulkan device: " << error.what() << '\n';
            return kSkip;
        }

        // A grey floor under the liquid and a grey wall far behind it.
        york::types::VisualAssetBundle bundle;
        bundle.meshes.push_back(quad({-40, -0.4f, 10}, {40, -0.4f, 10}, {40, -0.4f, -70}, {-40, -0.4f, -70}));
        bundle.meshes.push_back(quad({-60, -1, -60}, {60, -1, -60}, {60, 60, -60}, {-60, 60, -60}));
        // A checkerboard 2 m away: a light board, dark 8 cm squares on it (25
        // pixels a period: block matching cannot slip a whole square).
        bundle.meshes.push_back(quad({-0.6f, -0.6f, -2.0f}, {0.6f, -0.6f, -2.0f}, {0.6f, 0.6f, -2.0f},
                                     {-0.6f, 0.6f, -2.0f}));
        bundle.meshes.push_back(checkers(-1.998f, 0.64f, 0.08f));
        const auto handles = engine.loadSceneData(bundle);
        const std::vector<york::render::RenderItem> items{
            {.mesh = handles.meshes.at(0), .color = {0.45f, 0.45f, 0.45f, 1.0f}},
            {.mesh = handles.meshes.at(1), .color = {0.4f, 0.4f, 0.42f, 1.0f}},
        };
        // Near black, for the silhouette checks: an edge pixel blending the
        // liquid into it cannot be bright, so a bright one is a rim.
        const std::vector<york::render::RenderItem> darkItems{
            {.mesh = handles.meshes.at(0), .color = {0.01f, 0.01f, 0.01f, 1.0f}},
            {.mesh = handles.meshes.at(1), .color = {0.01f, 0.01f, 0.01f, 1.0f}},
        };
        const std::vector<york::render::RenderItem> boardItems{
            {.mesh = handles.meshes.at(0), .color = {0.45f, 0.45f, 0.45f, 1.0f}},
            {.mesh = handles.meshes.at(1), .color = {0.4f, 0.4f, 0.42f, 1.0f}},
            {.mesh = handles.meshes.at(2), .color = {0.8f, 0.8f, 0.8f, 1.0f}},
            {.mesh = handles.meshes.at(3), .color = {0.05f, 0.05f, 0.05f, 1.0f}},
        };
        engine.setViewportExtent(vk::Extent2D{kWidth, kHeight});
        const york::render::RenderCamera camera{
            .view = glm::lookAtRH(glm::vec3{0.0f}, glm::vec3{0, 0, -1}, glm::vec3{0, 1, 0}),
            .projection = glm::perspectiveRH_ZO(glm::radians(45.0f), 1.0f, 0.1f, 500.0f),
        };
        york::render::SkySettings sky{.enabled = true};
        sky.sunDirection = glm::normalize(glm::vec3{0.3f, 0.85f, 0.4f});
        sky.sunIlluminance = 3.0f;
        york::types::Light sun;
        sun.directionToLight = sky.sunDirection;
        sun.intensity = sky.sunIlluminance;
        sun.castsShadows = true;
        sun.shadowRadius = 30.0f;
        sun.distance = 100.0f;

        const auto renderWith = [&](const std::vector<york::render::FluidDraw> &fluids,
                                    const york::render::SkySettings &look, const std::string &name,
                                    const std::vector<york::render::RenderItem> &scene) {
            const york::render::RenderFrame frame{
                .camera = camera,
                .ambientColor = glm::vec3{0.0f},
                .items = scene,
                .fluids = fluids,
                .lights = {&sun, 1},
                .post = {.bloomIntensity = 0.0f},
                .sky = look,
            };
            for (int i = 0; i < 3; ++i)
                engine.renderFrame(frame);
            auto image = engine.captureViewport();
            save(image, name);
            return image;
        };
        const auto render = [&](const std::vector<york::render::FluidDraw> &fluids, const york::render::SkySettings &look,
                                const std::string &name, const bool dark = false) {
            return renderWith(fluids, look, name, dark ? darkItems : items);
        };
        // Pixels per metre one metre away (the camera's 45 degrees, 256 high).
        const float pixelsPerMetre = camera.projection[1][1] * static_cast<float>(kHeight) * 0.5f;
        const auto empty = render({}, sky, "empty");
        const auto emptyDark = render({}, sky, "empty_dark", true);

        // A real surface-layer film on a flat unobstructed receiver. The
        // underlying opaque scene is constant; only sunlight shadowing changes.
        if (std::getenv("YORK_FILM_SHADOW_TEST") != nullptr) {
            const std::vector<york::render::RenderItem> floorOnly{items.front()};
            york::render::SkySettings grazing = sky;
            grazing.sunDirection = glm::normalize(glm::vec3{-0.5f, 0.10f, 0.86f});
            grazing.sunIlluminance = 8.0f;
            sun.directionToLight = grazing.sunDirection;
            sun.intensity = grazing.sunIlluminance;
            sun.castsShadows = false;
            const auto uncoated = renderWith({}, grazing, "film_uncoated", floorOnly);
            york::fluid::LiquidFrame deposit;
            deposit.sequence = 1;
            deposit.dt = 1.0f / 60.0f;
            deposit.surface.focus = {0.0f, -0.4f, -1.4f};
            deposit.surface.materials.resize(1);
            deposit.surface.ground.push_back({.position = {0.0f, -0.55f, -1.4f}, .extents = {2.0f, 0.15f, 2.0f}});
            deposit.surface.groundVersion = 1;
            for (int x = -18; x <= 18; ++x)
                for (int z = -16; z <= 16; ++z)
                    deposit.surface.deposits.push_back({{x * 0.025f, -0.4f, -1.4f + z * 0.025f}, 2.0e-6f, 0});
            engine.stepLiquid(deposit);
            york::render::FluidDraw film;
            film.run = 0;
            film.albedo = {0.53f, 0.08f, 0.02f};
            film.opacity = 1.0f;
            film.roughness = 0.23f;
            const auto litFilm = renderWith({film}, grazing, "film_shadow_off", floorOnly);
            sun.castsShadows = true;
            const auto shadowFilm = renderWith({film}, grazing, "film_shadow_on", floorOnly);
            int covered = 0, incorrect = 0, peak = 0;
            const auto sum = [](const Rgb c) { return c.r + c.g + c.b; };
            for (uint32_t y = kHeight / 2; y < kHeight - 5; ++y)
                for (uint32_t x = 5; x < kWidth - 5; ++x) {
                    const auto base = texel(uncoated, x, y);
                    const auto coat = texel(litFilm, x, y);
                    if (std::abs(sum(base) - sum(coat)) < 18) continue;
                    ++covered;
                    const int delta = std::abs(sum(coat) - sum(texel(shadowFilm, x, y)));
                    incorrect += delta > 8;
                    peak = std::max(peak, delta);
                }
            std::cout << "film shadow: covered " << covered << ", incorrect " << incorrect
                      << ", peak RGB sum " << peak << '\n';
            require(covered > 500, "GPU surface layer did not draw a visible film");
            require(incorrect == 0, "unoccluded liquid film has false shadows");
            return 0;
        }

        // (a) A single-file stream falling at 2 m/s, 1.5 m away, drops 1.2
        // radii apart: a thin straight filament (long and narrow, as narrow
        // along its whole length), not a string of beads.
        {
            constexpr float r = 0.01f;
            std::vector<york::render::FluidParticle> stream;
            for (int i = 0; i < 60; ++i)
                stream.push_back({glm::vec4{0.0f, -0.35f + 1.2f * r * static_cast<float>(i), -1.5f, r},
                                  glm::vec4{0.0f, -2.0f, 0.0f, 0.0f}});
            york::render::FluidDraw water = blood(stream);
            water.absorption = {0.4f, 0.08f, 0.05f};
            water.albedo = {0.0f, 0.0f, 0.0f};
            water.scattering = 0.0f;
            water.reflectance = 0.02f;
            water.ior = 1.33f;
            york::render::FluidDraw dark = blood(stream);
            const auto image = render({dark}, sky, "stream");
            render({water}, sky, "stream_water");
            const std::vector<uint8_t> mask = liquidMask(image, empty);
            const Box box = bounds(mask);
            const float length = static_cast<float>(box.maxY - box.minY + 1);
            // Its width row by row, over the middle 80% of its length.
            int widest = 0, narrowest = 1 << 20;
            const int skip = (box.maxY - box.minY) / 10;
            for (int y = box.minY + skip; y <= box.maxY - skip; ++y) {
                int row = 0;
                for (int x = box.minX; x <= box.maxX; ++x)
                    row += mask[y * kWidth + x];
                widest = std::max(widest, row);
                narrowest = std::min(narrowest, row);
            }
            const float diameter = 2.0f * r * pixelsPerMetre / 1.5f;
            std::cout << "stream: " << length << " pixels long, " << narrowest << ".." << widest
                      << " wide (a drop is " << diameter << " across)\n";
            require(box.count > 50, "the stream was not drawn");
            require(length / static_cast<float>(widest) >= 4.0f, "the stream is not a long thin line");
            require(static_cast<float>(widest) <= 1.5f * diameter, "the stream is wider than 1.5 drop diameters");
            require(widest - narrowest <= 2, "the stream's width varies along it (beads, not a filament)");
        }

        // (b) A drop on its own at 10 m/s across the view, 1 m away: swept
        // for the 1/120 s shutter, 2r + |v| t long on screen (within 25%),
        // as wide as the drop.
        constexpr float kShutter = 1.0f / 120.0f;
        {
            constexpr float r = 0.02f;
            const std::vector<york::render::FluidParticle> drop{
                {glm::vec4{0.0f, 0.0f, -1.0f, r}, glm::vec4{10.0f, 0.0f, 0.0f, 0.0f}}};
            york::render::FluidDraw draw = blood(drop);
            draw.stretch = kShutter;
            const auto image = render({draw}, sky, "fast_drop");
            const Box box = bounds(liquidMask(image, empty));
            const float across = static_cast<float>(box.maxX - box.minX + 1);
            const float down = static_cast<float>(box.maxY - box.minY + 1);
            const float expected = (2.0f * r + 10.0f * kShutter) * pixelsPerMetre;
            std::cout << "fast drop: " << across << " x " << down << " pixels, expected " << expected << " long\n";
            require(box.count > 20, "the fast drop was not drawn");
            require(std::abs(across - expected) <= 0.25f * expected, "a fast drop is not swept by |v| * shutter");
            require(down <= 1.25f * 2.0f * r * pixelsPerMetre, "a fast drop is wider than itself");
        }
        // The same fast drop 4 m away (1.5 pixels in radius, a sprite): still
        // drawn, as a streak.
        {
            constexpr float r = 0.02f;
            const std::vector<york::render::FluidParticle> drop{
                {glm::vec4{0.0f, 0.0f, -4.0f, r}, glm::vec4{10.0f, 0.0f, 0.0f, 0.0f}}};
            york::render::FluidDraw draw = blood(drop);
            draw.stretch = kShutter;
            const auto image = render({draw}, sky, "fast_drop_far");
            const Box box = bounds(liquidMask(image, empty));
            const float across = static_cast<float>(box.maxX - box.minX + 1);
            const float expected = (2.0f * r + 10.0f * kShutter) * pixelsPerMetre / 4.0f;
            std::cout << "fast drop at 4 m: " << box.count << " pixels, " << across << " across, expected " << expected
                      << '\n';
            require(box.count > 5, "a far fast drop (a sprite) is not drawn");
            require(std::abs(across - expected) <= 0.25f * expected + 1.0f, "a far fast drop is not drawn as a streak");
        }
        // (c) The same drop at 0.2 m/s: round.
        {
            constexpr float r = 0.02f;
            const std::vector<york::render::FluidParticle> drop{
                {glm::vec4{0.0f, 0.0f, -1.0f, r}, glm::vec4{0.2f, 0.0f, 0.0f, 0.0f}}};
            york::render::FluidDraw draw = blood(drop);
            draw.stretch = kShutter;
            const auto image = render({draw}, sky, "slow_drop");
            const Box box = bounds(liquidMask(image, empty));
            const float across = static_cast<float>(box.maxX - box.minX + 1);
            const float down = static_cast<float>(box.maxY - box.minY + 1);
            std::cout << "slow drop: " << across << " x " << down << " pixels\n";
            require(box.count > 20, "the slow drop was not drawn");
            require(across / down <= 1.15f && down / across <= 1.15f, "a slow drop is not round");
        }

        // (d) Clear water 1 m away in front of a checkerboard 2 m away: a
        // film 2 mm thick barely moves the board (<= 2 pixels), a slab 5 cm
        // thick moves it visibly more, but not wildly.
        {
            const auto water = [&](const std::vector<york::render::FluidParticle> &particles) {
                york::render::FluidDraw draw = blood(particles);
                draw.absorption = {0.4f, 0.08f, 0.05f};
                draw.albedo = {0.0f, 0.0f, 0.0f};
                draw.scattering = 0.0f;
                draw.reflectance = 0.02f;
                draw.roughness = 0.02f;
                draw.ior = 1.33f;
                return draw;
            };
            // One layer of 0.7 mm drops 0.84 mm apart: about 2 mm of water
            // (its volume spread over the layer), 12 cm square.
            std::vector<york::render::FluidParticle> film;
            {
                constexpr float r = 0.0007f, spacing = 1.2f * r;
                const int n = static_cast<int>(0.06f / spacing);
                for (int y = -n; y <= n; ++y)
                    for (int x = -n; x <= n; ++x)
                        film.push_back({glm::vec4{spacing * static_cast<float>(x), spacing * static_cast<float>(y),
                                                  -1.0f, r},
                                        glm::vec4{0.0f}});
            }
            // Eight layers of 5 mm drops 6 mm apart: about 5 cm, 12 cm square.
            std::vector<york::render::FluidParticle> slab;
            {
                constexpr float r = 0.005f, spacing = 1.2f * r;
                for (int z = 0; z < 8; ++z)
                    for (int y = -10; y <= 10; ++y)
                        for (int x = -10; x <= 10; ++x)
                            slab.push_back({glm::vec4{spacing * static_cast<float>(x), spacing * static_cast<float>(y),
                                                      -1.0f - spacing * static_cast<float>(z), r},
                                            glm::vec4{0.0f}});
            }
            const auto board = renderWith({}, sky, "board", boardItems);
            const auto filmImage = renderWith({water(film)}, sky, "board_film", boardItems);
            const auto slabImage = renderWith({water(slab)}, sky, "board_slab", boardItems);
            int filmWindows = 0, slabWindows = 0;
            // The liquid's area: its 12 cm square 1 m away, both centred on
            // the view.
            std::vector<uint8_t> square(static_cast<size_t>(kWidth) * kHeight, 0);
            const int half = static_cast<int>(0.06f * pixelsPerMetre);
            for (int y = 128 - half; y < 128 + half; ++y)
                for (int x = 128 - half; x < 128 + half; ++x)
                    square[y * kWidth + x] = 1;
            const float filmShift = largestShift(filmImage, board, square, filmWindows);
            const float slabShift = largestShift(slabImage, board, square, slabWindows);
            std::cout << "refraction: 2 mm film moves the board up to " << filmShift << " pixels (" << filmWindows
                      << " windows), 5 cm slab up to " << slabShift << " pixels (" << slabWindows << " windows)\n";
            require(filmWindows > 20 && slabWindows > 20, "too little of the board seen through the water");
            require(filmShift <= 2.0f, "a 2 mm film of water distorts what is behind it");
            require(slabShift >= filmShift + 1.0f, "5 cm of water bends what is behind no more than a film");
            require(slabShift <= 12.0f, "5 cm of water bends what is behind too far");
        }

        // A ball of blood 3 m away (about 30 pixels across) and the same at
        // 12 m (about 8), and a ball of water: no bright silhouette.
        const std::vector<york::render::FluidParticle> nearBlob = blob({0.0f, 0.0f, -3.0f}, 0.15f, 0.02f);
        const std::vector<york::render::FluidParticle> farBlob = blob({0.0f, 0.0f, -12.0f}, 0.15f, 0.02f);
        const auto nearImage = render({blood(nearBlob)}, sky, "blob_near");
        checkNoRim(render({blood(nearBlob)}, sky, "blob_near_dark", true), emptyDark, "blob at 3 m");
        checkNoRim(render({blood(farBlob)}, sky, "blob_far_dark", true), emptyDark, "blob at 12 m");
        {
            york::render::FluidDraw water = blood(farBlob);
            water.absorption = {0.4f, 0.08f, 0.05f};
            water.albedo = {0.0f, 0.0f, 0.0f};
            water.scattering = 0.0f;
            water.reflectance = 0.02f;
            water.ior = 1.33f;
            checkNoRim(render({water}, sky, "water_far_dark", true), emptyDark, "water at 12 m", 100.0f);
        }
        // Separate drops too small for the surface (sprites), 25 m away.
        {
            std::vector<york::render::FluidParticle> drops;
            for (int i = 0; i < 8; ++i)
                drops.push_back({glm::vec4{-1.4f + 0.4f * static_cast<float>(i), 0.3f, -25.0f, 0.03f}, glm::vec4{0.0f}});
            checkNoRim(render({blood(drops)}, sky, "drops_far_dark", true), emptyDark, "drops at 25 m");
        }

        // Fog over the scene: the liquid is fogged as far as it is (3 m), not
        // as far as the wall behind it (60 m), nor left clear.
        {
            york::render::SkySettings foggy = sky;
            foggy.fogDensity = 0.08f;
            foggy.fogHeightFalloff = 0.0f;
            const auto fogged = render({blood(nearBlob)}, foggy, "blob_fog");
            const auto foggedEmpty = render({}, foggy, "empty_fog");
            const Box box = bounds(liquidMask(nearImage, empty));
            const uint32_t cx = static_cast<uint32_t>((box.minX + box.maxX) / 2);
            const uint32_t cy = static_cast<uint32_t>((box.minY + box.maxY) / 2);
            const Rgb clear = texel(nearImage, cx, cy);
            const Rgb inFog = texel(fogged, cx, cy);
            const Rgb wall = texel(foggedEmpty, cx, cy);
            std::cout << "liquid " << show(clear) << " -> in fog " << show(inFog) << ", the fogged wall behind "
                      << show(wall) << '\n';
            require(inFog.distance(clear) > 8, "fog does not land on the liquid (composited after the fog?)");
            require(inFog.distance(wall) > 40,
                    "the liquid is fogged as if it were the wall behind it (its depth was not written)");
        }

        // A liquid that casts shadows darkens the floor under it.
        {
            const std::vector<york::render::FluidParticle> low = blob({0.0f, -0.2f, -3.0f}, 0.15f, 0.02f);
            york::render::FluidDraw lit = blood(low);
            york::render::FluidDraw shading = lit;
            shading.castShadows = true;
            const auto without = render({lit}, sky, "no_shadow");
            const auto with = render({shading}, sky, "shadow");
            const std::vector<uint8_t> mask = liquidMask(without, empty);
            int darker = 0;
            for (uint32_t y = 0; y < kHeight; ++y)
                for (uint32_t x = 0; x < kWidth; ++x)
                    if (mask[y * kWidth + x] == 0 && texel(without, x, y).luminance() - texel(with, x, y).luminance() > 15.0f)
                        ++darker;
            std::cout << "floor pixels darkened by the liquid's shadow: " << darker << '\n';
            require(darker > 30, "the liquid casts no shadow");
        }
        std::cout << "fluid render checks passed\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
