#include <chrono>
#include <cstdint>
#include <limits>
#include <thread>
#include <utility>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <glm/gtc/matrix_transform.hpp>

#include "engine/render/pbr_material_store.hxx"

namespace {
    namespace fs = std::filesystem;
    using york::engine::PbrMaterialStore;

    void check(bool condition, const char *message) {
        if (!condition) throw std::runtime_error(message);
    }

    // A flat-colour 24-bit BMP. The decoder sniffs the real format from the
    // bytes, so it loads under the .jpg names the store asks for.
    void writeBmp(const fs::path &path, int size, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        const int rowBytes = size * 3;  // size is a multiple of 4 -> no padding
        const std::uint32_t pixelBytes = static_cast<std::uint32_t>(rowBytes * size);
        std::vector<std::uint8_t> out(54 + pixelBytes, 0);
        auto put32 = [&](std::size_t at, std::uint32_t v) { for (int i = 0; i < 4; ++i) out[at + i] = (v >> (8 * i)) & 0xff; };
        out[0] = 'B'; out[1] = 'M';
        put32(2, 54 + pixelBytes); put32(10, 54); put32(14, 40);
        put32(18, size); put32(22, size);
        out[26] = 1; out[28] = 24;
        put32(34, pixelBytes);
        for (std::size_t i = 54; i < out.size(); i += 3) { out[i] = b; out[i + 1] = g; out[i + 2] = r; }
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(out.data()), static_cast<std::streamsize>(out.size()));
    }

    // Records what the store asks of the GPU, and hands out fake ids.
    struct FakeGpu {
        std::uint64_t nextMaterial{1}, nextBundle{1};
        int uploads{0}, swaps{0}, retires{0};
        york::types::VisualAssetBundle lastBundle;
        std::pair<york::render::MaterialId, york::render::MaterialId> lastSwap;
        york::render::SceneAssetHandles lastRetired;

        york::engine::PbrMaterialStore::GpuHooks hooks() {
            return {
                .upload = [this](const york::types::VisualAssetBundle &bundle) {
                    ++uploads;
                    lastBundle = bundle;
                    york::render::SceneAssetHandles h;
                    h.materials = {york::render::MaterialId{nextMaterial++}};
                    h.bundle = nextBundle++;
                    return h;
                },
                .swap = [this](york::render::MaterialId a, york::render::MaterialId b) { ++swaps; lastSwap = {a, b}; },
                .retire = [this](york::render::SceneAssetHandles h) { ++retires; lastRetired = std::move(h); },
            };
        }
    };

    void testTierPolicy() {
        using S = PbrMaterialStore;
        const float px = 935.0f;  // 1080p, 60 degree fov
        // 1 m from a 2 m tile: 1870 px per repeat -> 2048.
        check(S::tierFor(1.0f, 2.0f, px, 4096) == 2048, "close wall wants 2K");
        check(S::tierFor(0.4f, 2.0f, px, 4096) == 4096, "nose to the wall wants 4K");
        check(S::tierFor(0.4f, 2.0f, px, 2048) == 2048, "cap limits the tier");
        check(S::tierFor(4.0f, 2.0f, px, 4096) == 512, "4 m away is 512");
        check(S::tierFor(200.0f, 2.0f, px, 4096) == 256, "far away hits the floor");
        check(S::tierFor(std::numeric_limits<float>::infinity(), 2.0f, px, 4096) == 256, "unseen is the floor");
        check(S::tierBytes(1024) == 16ull * 1024 * 1024, "1K tier is 16 MiB");

        // Budget: three 2K wants (64 MiB each) into 100 MiB. The farthest
        // shrinks first.
        const std::vector<S::TierRequest> reqs{
            {.desired = 2048, .ceiling = 4096, .distance = 1.0f},
            {.desired = 2048, .ceiling = 4096, .distance = 2.0f},
            {.desired = 2048, .ceiling = 4096, .distance = 3.0f},
        };
        const auto plan = S::planTiers(reqs, 100ull << 20);
        check(plan[0] == 2048, "nearest keeps its tier");
        check(plan[2] < plan[0], "farthest shrinks first");
        std::uint64_t total = 0;
        for (auto t : plan) total += S::tierBytes(t);
        check(total <= (100ull << 20), "plan fits the budget");
        const auto none = S::planTiers(reqs, 0);
        check(none[0] == 256 && none[1] == 256 && none[2] == 256, "impossible budget bottoms out at the floor");
        const auto small = S::planTiers(std::vector<S::TierRequest>{{.desired = 4096, .ceiling = 1024, .distance = 1.0f}}, 1ull << 40);
        check(small[0] == 1024, "ceiling (source size) clamps the tier");
    }

    void testStreaming() {
        const fs::path root = fs::temp_directory_path() / "york_pbr_stream_test";
        fs::remove_all(root);
        for (const char *name : {"StreamA", "StreamB"}) {
            const fs::path dir = root / "materials" / name;
            fs::create_directories(dir);
            for (const char *f : {"albedo", "normal", "roughness", "ao", "metalness", "height"})
                writeBmp(dir / (std::string(f) + ".jpg"), 1024, 120, 120, 255);
            std::ofstream(dir / "material.json") << R"({"tile_metres": 2.0, "height_metres": 0.03, "porosity": 0.5})";
        }
        FakeGpu gpu;
        PbrMaterialStore store;
        store.setGpu(gpu.hooks());
        store.scan(root);
        store.setMaxResolution(4096);

        const auto idA = store.resolve("StreamA");
        check(idA.has_value() && gpu.uploads == 1, "first use uploads once");
        check(store.residentTier("StreamA") == 512, "first load is the small tier");
        check(gpu.lastBundle.images[0].width == 512, "first bundle is 512 px");

        auto item = [&](york::render::MaterialId id, float z) {
            york::render::RenderItem it;
            it.materialOverride = id;
            it.worldTransform = glm::translate(glm::mat4(1.0f), glm::vec3(0, 0, z)) * glm::scale(glm::mat4(1.0f), glm::vec3(0.1f));
            return it;
        };
        double now = 100.0;
        auto settle = [&] {  // run updates until the in-flight decode lands
            for (int i = 0; i < 2000; ++i) {
                now += 0.016;
                store.update(now);
                if (!store.busy()) return;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            throw std::runtime_error("tier decode never finished");
        };
        auto frame = [&](york::render::MaterialId id, float z) {
            const auto items = std::vector{item(id, z)};
            store.observe(items, glm::vec3(0.0f), 935.0f);
            now += 0.016;
            store.update(now);
        };

        // Close: wants 2K but the source is 1K, so it climbs to 1024.
        frame(*idA, 1.0f);
        settle();
        check(store.residentTier("StreamA") == 1024, "close-up streams up to the source resolution");
        check(gpu.swaps == 1 && gpu.lastSwap.first == *idA, "new tier swapped in behind the same id");
        check(gpu.retires == 1 && gpu.lastRetired.materials.size() == 1 &&
              gpu.lastRetired.materials[0] == gpu.lastSwap.second, "old tier retired through the landing slot");
        check(*store.resolve("StreamA") == *idA, "the id parts hold never changes");
        check(store.nameOf(*idA) == std::string_view{"StreamA"}, "id still maps to its name");

        // Walk away: holds for the delay, then drops.
        frame(*idA, 200.0f);
        for (int i = 0; i < 20; ++i) frame(*idA, 200.0f);
        check(store.residentTier("StreamA") == 1024, "does not drop the instant it is far");
        now += 3.0;
        frame(*idA, 200.0f);
        settle();
        check(store.residentTier("StreamA") == 256, "far material shrinks to the floor tier");
        check(gpu.retires == 2, "shrinking retires the larger tier");

        // Budget pressure forces the farther one down even when both are near.
        const auto idB = store.resolve("StreamB");
        store.setBudgetBytes(PbrMaterialStore::tierBytes(1024) + PbrMaterialStore::tierBytes(256));
        for (int i = 0; i < 6; ++i) {
            const std::vector items{item(*idA, 1.0f), item(*idB, 3.0f)};
            store.observe(items, glm::vec3(0.0f), 935.0f);
            now += 0.016;
            store.update(now);
            settle();
        }
        check(store.residentTier("StreamA") == 1024, "nearest keeps the big tier under budget");
        check(store.residentTier("StreamB") <= 256, "farther is squeezed by the budget");
        check(store.residentBytes() <= store.budgetBytes(), "resident memory is within budget");
        fs::remove_all(root);
    }

    void testFixtureMaterial() {
        const fs::path root = fs::temp_directory_path() / "york_pbr_material_test";
        fs::remove_all(root);
        const fs::path dir = root / "materials" / "TestBrick";
        fs::create_directories(dir);
        writeBmp(dir / "albedo.jpg", 8, 200, 30, 20);
        writeBmp(dir / "normal.jpg", 8, 128, 128, 255);
        writeBmp(dir / "roughness.jpg", 8, 100, 100, 100);
        writeBmp(dir / "ao.jpg", 8, 50, 50, 50);
        writeBmp(dir / "metalness.jpg", 8, 200, 200, 200);
        writeBmp(dir / "height.jpg", 8, 77, 77, 77);
        std::ofstream(dir / "material.json") << R"({"name":"TestBrick","tile_metres": 1.5,"height_metres": 0.04,"porosity": 0.25})";
        // A half-downloaded set (no material.json) must be ignored.
        fs::create_directories(root / "materials" / "Partial");
        writeBmp(root / "materials" / "Partial" / "albedo.jpg", 8, 1, 2, 3);

        FakeGpu gpu;
        PbrMaterialStore store;
        store.setGpu(gpu.hooks());
        store.scan(root);

        check(store.has("TestBrick"), "complete set indexed");
        check(!store.has("Partial"), "incomplete set skipped");
        check(store.names().size() == 1, "exactly one material indexed");
        check(gpu.uploads == 0, "scan must not load anything");

        const auto id = store.resolve("TestBrick");
        check(id.has_value() && id->value == 1u, "first resolve uploads");
        check(store.resolve("TestBrick")->value == 1u && gpu.uploads == 1, "second resolve is cached");
        check(!store.resolve("Nope").has_value(), "unknown name has no id");
        check(store.nameOf(*id) == std::string_view{"TestBrick"}, "id maps back to its name");

        const auto &last = gpu.lastBundle;
        check(last.materials.size() == 1 && last.images.size() == 3 && last.textures.size() == 3, "bundle shape");
        const auto &m = last.materials[0];
        check(m.worldTileSize == 1.5f, "tile size from material.json");
        check(m.porosity == 0.25f, "porosity from material.json");
        check(m.parallaxScale > 0.0399f && m.parallaxScale < 0.0401f, "parallax depth from material.json");
        const auto &albedo = last.images[*m.baseColorTextureIndex];
        const auto &orm = last.images[*m.metallicRoughnessTextureIndex];
        const auto &normal = last.images[*m.normalMapTextureIndex];
        check(albedo.width == 8 && albedo.rgbaPixels[0] == 200 && albedo.rgbaPixels[1] == 30, "albedo decoded");
        check(orm.rgbaPixels[0] == 50 && orm.rgbaPixels[1] == 100 && orm.rgbaPixels[2] == 200, "ORM = ao/roughness/metal");
        check(normal.rgbaPixels[0] == 128 && normal.rgbaPixels[2] == 255, "normal kept");
        check(normal.rgbaPixels[3] == 77, "height packed into normal alpha");
        fs::remove_all(root);
    }

    // A facade's emission map (lit windows) is uploaded as the emissive
    // texture, scaled by emission_strength; without that field it is ignored.
    void testEmissionMap() {
        const fs::path root = fs::temp_directory_path() / "york_pbr_material_emission";
        fs::remove_all(root);
        for (const char *name : {"Lit", "Unlit"}) {
            const fs::path dir = root / "materials" / name;
            fs::create_directories(dir);
            writeBmp(dir / "albedo.jpg", 8, 90, 90, 90);
            writeBmp(dir / "normal.jpg", 8, 128, 128, 255);
            writeBmp(dir / "emission.jpg", 8, 255, 210, 140);
        }
        std::ofstream(root / "materials" / "Lit" / "material.json") << R"({"tile_metres": 12, "emission_strength": 4.0})";
        std::ofstream(root / "materials" / "Unlit" / "material.json") << R"({"tile_metres": 12})";

        FakeGpu gpu;
        PbrMaterialStore store;
        store.setGpu(gpu.hooks());
        store.scan(root);

        check(store.resolve("Lit").has_value(), "lit facade loads");
        const auto &lit = gpu.lastBundle;
        check(lit.images.size() == 4 && lit.textures.size() == 4, "emission adds a fourth image");
        const auto &m = lit.materials[0];
        check(m.emissiveTextureIndex.has_value(), "emissive texture bound");
        check(m.emissiveFactor == glm::vec3(4.0f), "emission strength from material.json");
        const auto &emission = lit.images[lit.textures[*m.emissiveTextureIndex].imageIndex];
        check(emission.rgbaPixels[0] == 255 && emission.rgbaPixels[1] == 210, "emission decoded");

        check(store.resolve("Unlit").has_value(), "unlit facade loads");
        const auto &unlit = gpu.lastBundle;
        check(unlit.images.size() == 3, "no emission_strength -> emission map not read");
        check(!unlit.materials[0].emissiveTextureIndex.has_value(), "no emissive texture");

        const auto tuning = PbrMaterialStore::parseTuning(R"({"tile_metres": 3, "porosity": 7, "emission_strength": -2})");
        check(tuning.tileMetres == 3.0f && tuning.porosity == 1.0f && tuning.emissionStrength == 0.0f,
              "tuning fields parse and clamp");
        fs::remove_all(root);
    }

    void testMissingMapsGetNeutralValues() {
        const fs::path root = fs::temp_directory_path() / "york_pbr_material_test2";
        fs::remove_all(root);
        const fs::path dir = root / "materials" / "Bare";
        fs::create_directories(dir);
        writeBmp(dir / "albedo.jpg", 4, 10, 20, 30);
        writeBmp(dir / "normal.jpg", 4, 128, 128, 255);
        std::ofstream(dir / "material.json") << R"({"name":"Bare","height_metres": 0.1})";
        FakeGpu gpu;
        PbrMaterialStore store;
        store.setGpu(gpu.hooks());
        store.scan(root);
        check(store.resolve("Bare").has_value(), "bare set loads");
        const auto &orm = gpu.lastBundle.images[1];
        check(orm.rgbaPixels[0] == 255 && orm.rgbaPixels[1] == 200 && orm.rgbaPixels[2] == 0, "neutral ORM defaults");
        check(gpu.lastBundle.materials[0].parallaxScale == 0.0f, "no height map -> no parallax");
        check(gpu.lastBundle.images[2].rgbaPixels[3] == 255, "flat height alpha");
        fs::remove_all(root);
    }

    // Against the real download, when present: every indexed set must decode.
    void testRealAssetsIfInstalled() {
        const fs::path root = PbrMaterialStore::locateAssetRoot();
        if (root.empty()) { std::cout << "  (no downloaded assets, skipping real-set check)\n"; return; }
        FakeGpu gpu;
        PbrMaterialStore store;
        store.setGpu(gpu.hooks());
        store.scan(root);
        std::size_t loaded = 0;
        for (const auto &name : store.names()) {
            check(store.resolve(name).has_value(), ("real material failed: " + name).c_str());
            for (const auto &image : gpu.lastBundle.images)
                check(image.rgbaPixels.size() == std::size_t(image.width) * image.height * 4u && image.width <= 512,
                      "real first tier is sane and small");
            ++loaded;
        }
        std::cout << "  loaded " << loaded << " real materials at the 512 first tier, resident "
                  << store.residentBytes() / (1 << 20) << " MiB\n";
    }
}

int main() {
    try {
        testTierPolicy();
        testFixtureMaterial();
        testStreaming();
        testMissingMapsGetNeutralValues();
        testEmissionMap();
        testRealAssetsIfInstalled();
        std::cout << "PbrMaterialTest passed\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "PbrMaterialTest FAILED: " << error.what() << '\n';
        return 1;
    }
}
