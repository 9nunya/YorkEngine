#include "engine/render/terrain_surface.hxx"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <future>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <vector>

#include "assets/image_decode.hxx"
#include "engine/render/pbr_material_store.hxx"

namespace york::engine {
    namespace fs = std::filesystem;

    namespace {
        // One layer's three maps, each size x size RGBA8.
        struct LayerImages {
            types::ImageData albedo;  // sRGB
            types::ImageData normal;  // +Y tangent normal, height in alpha
            types::ImageData orm;     // R occlusion, G roughness
            TerrainSurface::Layer meta;
        };

        [[nodiscard]] std::vector<std::uint8_t> readFile(const fs::path &path) {
            std::ifstream in(path, std::ios::binary);
            if (!in)
                return {};
            return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        }

        [[nodiscard]] types::ImageData blank(const std::uint32_t size, const std::string &name) {
            types::ImageData image;
            image.name = name;
            image.mimeType = "image/raw";
            image.width = size;
            image.height = size;
            image.rgbaPixels.assign(static_cast<std::size_t>(size) * size * 4u, 0u);
            return image;
        }

        [[nodiscard]] bool valid(const types::ImageData &image) {
            return image.width > 0 && image.height > 0 &&
                   image.rgbaPixels.size() == static_cast<std::size_t>(image.width) * image.height * 4u;
        }

        // Halves (2x2 box) while both sides are at least twice `size`, then
        // resamples bilinearly -- wrapping, since the layers tile -- to
        // exactly size x size. A 4K map becomes 1K by two exact halvings.
        [[nodiscard]] types::ImageData fitSquare(types::ImageData image, const std::uint32_t size) {
            while (image.width >= 2u * size && image.height >= 2u * size) {
                const std::uint32_t w = image.width / 2u, h = image.height / 2u;
                std::vector<std::uint8_t> out(static_cast<std::size_t>(w) * h * 4u);
                for (std::uint32_t y = 0; y < h; ++y) {
                    const std::uint8_t *row0 = &image.rgbaPixels[static_cast<std::size_t>(2u * y) * image.width * 4u];
                    const std::uint8_t *row1 = row0 + static_cast<std::size_t>(image.width) * 4u;
                    for (std::uint32_t x = 0; x < w; ++x)
                        for (std::uint32_t c = 0; c < 4u; ++c) {
                            const std::uint32_t sum = row0[(2u * x) * 4u + c] + row0[(2u * x + 1u) * 4u + c] +
                                                      row1[(2u * x) * 4u + c] + row1[(2u * x + 1u) * 4u + c];
                            out[(static_cast<std::size_t>(y) * w + x) * 4u + c] = static_cast<std::uint8_t>((sum + 2u) / 4u);
                        }
                }
                image.width = w;
                image.height = h;
                image.rgbaPixels = std::move(out);
            }
            if (image.width == size && image.height == size)
                return image;
            types::ImageData out = blank(size, image.name);
            const float sx = static_cast<float>(image.width) / static_cast<float>(size);
            const float sy = static_cast<float>(image.height) / static_cast<float>(size);
            const auto at = [&](std::int64_t x, std::int64_t y, std::uint32_t c) {
                x = ((x % image.width) + image.width) % image.width;
                y = ((y % image.height) + image.height) % image.height;
                return static_cast<float>(image.rgbaPixels[(static_cast<std::size_t>(y) * image.width + x) * 4u + c]);
            };
            for (std::uint32_t y = 0; y < size; ++y)
                for (std::uint32_t x = 0; x < size; ++x) {
                    const float fx = (static_cast<float>(x) + 0.5f) * sx - 0.5f;
                    const float fy = (static_cast<float>(y) + 0.5f) * sy - 0.5f;
                    const auto x0 = static_cast<std::int64_t>(std::floor(fx));
                    const auto y0 = static_cast<std::int64_t>(std::floor(fy));
                    const float tx = fx - static_cast<float>(x0), ty = fy - static_cast<float>(y0);
                    for (std::uint32_t c = 0; c < 4u; ++c) {
                        const float top = at(x0, y0, c) + (at(x0 + 1, y0, c) - at(x0, y0, c)) * tx;
                        const float bottom = at(x0, y0 + 1, c) + (at(x0 + 1, y0 + 1, c) - at(x0, y0 + 1, c)) * tx;
                        out.rgbaPixels[(static_cast<std::size_t>(y) * size + x) * 4u + c] =
                            static_cast<std::uint8_t>(std::clamp(top + (bottom - top) * ty + 0.5f, 0.0f, 255.0f));
                    }
                }
            return out;
        }

        [[nodiscard]] types::ImageData decodeFit(const fs::path &path, const std::uint32_t size) {
            const auto bytes = readFile(path);
            if (bytes.empty())
                return {};
            types::ImageData image = assets::decodeImage(path.filename().string(), "image/jpeg", bytes);
            if (!valid(image))
                return {};
            return fitSquare(std::move(image), size);
        }

        // ---- procedural stand-ins --------------------------------------------

        [[nodiscard]] std::uint32_t mix32(std::uint32_t x) {
            x ^= x >> 16;
            x *= 0x7feb352dU;
            x ^= x >> 15;
            x *= 0x846ca68bU;
            x ^= x >> 16;
            return x;
        }

        // Value noise in 0..1 that wraps every `period` cells.
        [[nodiscard]] float periodicNoise(const float x, const float y, const int period, const std::uint32_t seed) {
            const int ix = static_cast<int>(std::floor(x)), iy = static_cast<int>(std::floor(y));
            float fx = x - static_cast<float>(ix), fy = y - static_cast<float>(iy);
            fx = fx * fx * (3.0f - 2.0f * fx);
            fy = fy * fy * (3.0f - 2.0f * fy);
            const auto at = [&](const int cx, const int cy) {
                const auto wx = static_cast<std::uint32_t>(((cx % period) + period) % period);
                const auto wy = static_cast<std::uint32_t>(((cy % period) + period) % period);
                return static_cast<float>(mix32(wx * 0x8da6b343U ^ mix32(wy * 0xd8163841U ^ seed)) & 0xffffffU) /
                       16777215.0f;
            };
            const float top = at(ix, iy) + (at(ix + 1, iy) - at(ix, iy)) * fx;
            const float bottom = at(ix, iy + 1) + (at(ix + 1, iy + 1) - at(ix, iy + 1)) * fx;
            return top + (bottom - top) * fy;
        }

        [[nodiscard]] float periodicFbm(const float u, const float v, const int basePeriod, const std::uint32_t seed,
                                        const int octaves) {
            float sum = 0.0f, amplitude = 0.5f, total = 0.0f;
            int period = basePeriod;
            for (int octave = 0; octave < octaves; ++octave) {
                sum += periodicNoise(u * static_cast<float>(period), v * static_cast<float>(period), period,
                                     seed + static_cast<std::uint32_t>(octave) * 977U) * amplitude;
                total += amplitude;
                amplitude *= 0.5f;
                period *= 2;
            }
            return sum / total;
        }

        struct RoleLook {
            glm::vec3 colour;     // sRGB
            float variation;      // how much the colour wanders
            float roughness;
            float bumpPeriod;     // base noise cells per repeat
            float relief;         // normal strength of the bumps
        };

        [[nodiscard]] RoleLook roleLook(const std::uint32_t role) {
            switch (role) {
                case TerrainSurface::Grass: return {{0.27f, 0.36f, 0.14f}, 0.35f, 0.9f, 16.0f, 1.5f};
                case TerrainSurface::DryGrass: return {{0.50f, 0.47f, 0.28f}, 0.3f, 0.9f, 16.0f, 1.5f};
                case TerrainSurface::Dirt: return {{0.40f, 0.31f, 0.22f}, 0.25f, 0.92f, 8.0f, 2.0f};
                case TerrainSurface::Damp: return {{0.25f, 0.21f, 0.16f}, 0.25f, 0.75f, 8.0f, 1.5f};
                case TerrainSurface::Scree: return {{0.47f, 0.45f, 0.42f}, 0.3f, 0.85f, 16.0f, 4.0f};
                case TerrainSurface::Rock: return {{0.43f, 0.41f, 0.38f}, 0.25f, 0.8f, 4.0f, 3.0f};
                case TerrainSurface::Cliff: return {{0.36f, 0.35f, 0.33f}, 0.25f, 0.8f, 4.0f, 4.0f};
                default: return {{0.90f, 0.92f, 0.95f}, 0.05f, 0.55f, 8.0f, 1.0f};
            }
        }

        [[nodiscard]] LayerImages proceduralLayer(const std::uint32_t role, const std::uint32_t size,
                                                  const std::string &name) {
            const RoleLook look = roleLook(role);
            LayerImages out;
            out.albedo = blank(size, name + "_albedo");
            out.normal = blank(size, name + "_normal");
            out.orm = blank(size, name + "_orm");
            const auto period = static_cast<int>(look.bumpPeriod);
            const std::uint32_t seed = 0x51u + role * 131u;
            std::vector<float> height(static_cast<std::size_t>(size) * size);
            for (std::uint32_t y = 0; y < size; ++y)
                for (std::uint32_t x = 0; x < size; ++x) {
                    const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(size);
                    const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(size);
                    height[static_cast<std::size_t>(y) * size + x] = periodicFbm(u, v, period, seed, 4);
                }
            const auto h = [&](const std::int64_t x, const std::int64_t y) {
                const auto wx = static_cast<std::size_t>(((x % size) + size) % size);
                const auto wy = static_cast<std::size_t>(((y % size) + size) % size);
                return height[wy * size + wx];
            };
            const float slopeScale = look.relief * static_cast<float>(size) / 256.0f;
            for (std::uint32_t y = 0; y < size; ++y)
                for (std::uint32_t x = 0; x < size; ++x) {
                    const std::size_t px = (static_cast<std::size_t>(y) * size + x) * 4u;
                    const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(size);
                    const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(size);
                    const float hv = h(x, y);
                    const float tint = periodicFbm(u, v, 2, seed + 7u, 3);
                    const glm::vec3 c = glm::clamp(look.colour * (1.0f + (tint - 0.5f) * look.variation * 2.0f) *
                                                       (0.8f + 0.4f * hv), 0.0f, 1.0f);
                    out.albedo.rgbaPixels[px + 0] = static_cast<std::uint8_t>(c.r * 255.0f + 0.5f);
                    out.albedo.rgbaPixels[px + 1] = static_cast<std::uint8_t>(c.g * 255.0f + 0.5f);
                    out.albedo.rgbaPixels[px + 2] = static_cast<std::uint8_t>(c.b * 255.0f + 0.5f);
                    out.albedo.rgbaPixels[px + 3] = 255u;
                    const float dx = (h(x + 1, y) - h(x - 1, y)) * slopeScale;
                    const float dy = (h(x, y + 1) - h(x, y - 1)) * slopeScale;
                    const glm::vec3 n = glm::normalize(glm::vec3{-dx, -dy, 1.0f});
                    out.normal.rgbaPixels[px + 0] = static_cast<std::uint8_t>((n.x * 0.5f + 0.5f) * 255.0f + 0.5f);
                    out.normal.rgbaPixels[px + 1] = static_cast<std::uint8_t>((n.y * 0.5f + 0.5f) * 255.0f + 0.5f);
                    out.normal.rgbaPixels[px + 2] = static_cast<std::uint8_t>((n.z * 0.5f + 0.5f) * 255.0f + 0.5f);
                    out.normal.rgbaPixels[px + 3] = static_cast<std::uint8_t>(std::clamp(hv, 0.0f, 1.0f) * 255.0f + 0.5f);
                    out.orm.rgbaPixels[px + 0] = static_cast<std::uint8_t>((0.75f + 0.25f * hv) * 255.0f + 0.5f);
                    out.orm.rgbaPixels[px + 1] = static_cast<std::uint8_t>(look.roughness * 255.0f + 0.5f);
                    out.orm.rgbaPixels[px + 2] = 0u;
                    out.orm.rgbaPixels[px + 3] = 255u;
                }
            return out;
        }

        // A downloaded material's maps at size x size, or nullopt when its
        // folder is incomplete or a map will not decode.
        [[nodiscard]] std::optional<LayerImages> photographicLayer(const fs::path &dir, const std::uint32_t size,
                                                                   const std::string &name) {
            std::error_code ec;
            if (!fs::exists(dir / "material.json", ec) || !fs::exists(dir / "albedo.jpg", ec) ||
                !fs::exists(dir / "normal.jpg", ec))
                return std::nullopt;
            LayerImages out;
            out.albedo = decodeFit(dir / "albedo.jpg", size);
            types::ImageData normal = decodeFit(dir / "normal.jpg", size);
            if (!valid(out.albedo) || !valid(normal))
                return std::nullopt;
            const types::ImageData height = decodeFit(dir / "height.jpg", size);
            const types::ImageData rough = decodeFit(dir / "roughness.jpg", size);
            const types::ImageData ao = decodeFit(dir / "ao.jpg", size);
            out.orm = blank(size, name + "_orm");
            for (std::size_t i = 0, n = static_cast<std::size_t>(size) * size; i < n; ++i) {
                normal.rgbaPixels[i * 4u + 3u] = valid(height) ? height.rgbaPixels[i * 4u] : 128u;
                out.orm.rgbaPixels[i * 4u + 0] = valid(ao) ? ao.rgbaPixels[i * 4u] : 255u;
                out.orm.rgbaPixels[i * 4u + 1] = valid(rough) ? rough.rgbaPixels[i * 4u] : 220u;
                out.orm.rgbaPixels[i * 4u + 3] = 255u;
                out.albedo.rgbaPixels[i * 4u + 3] = 255u;
            }
            out.normal = std::move(normal);
            const auto bytes = readFile(dir / "material.json");
            const PbrMaterialStore::Tuning tuning = PbrMaterialStore::parseTuning(std::string(bytes.begin(), bytes.end()));
            out.meta.tileMetres = std::max(tuning.tileMetres, 0.1f);
            out.meta.photographic = true;
            return out;
        }

        [[nodiscard]] bool proceduralForced() {
            const char *flag = std::getenv("YORK_PROCEDURAL_MATERIALS");
            return flag != nullptr && flag[0] != '\0' && flag[0] != '0';
        }
    }

    const TerrainSurface::LayerNames &TerrainSurface::defaultLayers() {
        static const LayerNames names{"GrassGround", "GrassDry", "Soil", "ForestFloor",
                                      "DirtRocky", "RockGrey", "RockJagged", "Snow"};
        return names;
    }

    std::uint32_t TerrainSurface::padFor(const std::uint32_t layerSize) noexcept {
        return std::max(layerSize / 16u, 4u);
    }

    float TerrainSurface::maxLod(const std::uint32_t layerSize) noexcept {
        // The border halves with every mip; keep two texels of it.
        return std::max(std::log2(static_cast<float>(padFor(layerSize))) - 1.0f, 0.0f);
    }

    void TerrainSurface::packCell(const types::ImageData &layer, types::ImageData &atlas, const std::uint32_t index) {
        const std::uint32_t size = layer.width;
        if (layer.height != size || !valid(layer))
            throw std::invalid_argument("terrain layer must be a square RGBA image");
        const std::uint32_t pad = padFor(size);
        const std::uint32_t cell = cellFor(size);
        if (atlas.width != cell * kColumns || atlas.height != cell * kRows || !valid(atlas))
            throw std::invalid_argument("terrain atlas has the wrong size for its layers");
        if (index >= kLayers)
            throw std::out_of_range("terrain layer index");
        const std::uint32_t originX = (index % kColumns) * cell;
        const std::uint32_t originY = (index / kColumns) * cell;
        for (std::uint32_t y = 0; y < cell; ++y) {
            // Texel of the layer this row shows, wrapped around its edges.
            const std::uint32_t sy = (y + size - pad % size) % size;
            const std::uint8_t *src = &layer.rgbaPixels[static_cast<std::size_t>(sy) * size * 4u];
            std::uint8_t *dst = &atlas.rgbaPixels[(static_cast<std::size_t>(originY + y) * atlas.width + originX) * 4u];
            for (std::uint32_t x = 0; x < cell; ++x) {
                const std::uint32_t sx = (x + size - pad % size) % size;
                std::copy_n(src + static_cast<std::size_t>(sx) * 4u, 4u, dst + static_cast<std::size_t>(x) * 4u);
            }
        }
    }

    std::array<glm::vec4, TerrainSurface::kParamVectors> TerrainSurface::shaderParams(
        const std::array<Layer, kLayers> &layers, const std::uint32_t layerSize) {
        std::array<glm::vec4, kParamVectors> p{};
        for (std::uint32_t i = 0; i < kLayers; ++i) {
            const std::size_t lane = i % 4u, block = i / 4u;
            p[0 + block][static_cast<glm::length_t>(lane)] = std::max(layers[i].tileMetres, 0.05f);
            p[2 + block][static_cast<glm::length_t>(lane)] = layers[i].triplanar ? 1.0f : 0.0f;
            p[4 + block][static_cast<glm::length_t>(lane)] = layers[i].normalStrength;
        }
        const float border = static_cast<float>(padFor(layerSize)) / static_cast<float>(cellFor(layerSize));
        p[6] = {static_cast<float>(kColumns), static_cast<float>(kRows), border, maxLod(layerSize)};
        // Height-blend depth (in the height maps' 0..1), brightness
        // variation over tens of metres, the broad sample's scale (repeats
        // per repeat) and its share at full distance.
        p[7] = {0.18f, 0.22f, 0.19f, 0.5f};
        // The broad sample fades in between these distances (metres).
        p[8] = {6.0f, 45.0f, 0.0f, 0.0f};
        return p;
    }

    std::uint32_t TerrainSurface::configuredLayerSize() {
        std::uint32_t size = 1024u;
        if (const char *text = std::getenv("YORK_TERRAIN_LAYER_RES"); text != nullptr) {
            const long value = std::strtol(text, nullptr, 10);
            if (value >= 128 && value <= 2048 && std::has_single_bit(static_cast<unsigned long>(value)))
                size = static_cast<std::uint32_t>(value);
            else
                std::fprintf(stderr, "[york] YORK_TERRAIN_LAYER_RES must be a power of two in 128..2048\n");
        }
        return size;
    }

    TerrainSurface::Built TerrainSurface::build(const fs::path &assetRoot, const LayerNames &names,
                                                const std::uint32_t layerSize, const bool photographic) {
        if (layerSize < 16u || !std::has_single_bit(layerSize))
            throw std::invalid_argument("terrain layer size must be a power of two");
        const bool disk = photographic && !proceduralForced() && !assetRoot.empty();
        // Every layer decodes on its own worker (five JPEGs each).
        std::array<std::future<LayerImages>, kLayers> work;
        for (std::uint32_t i = 0; i < kLayers; ++i) {
            work[i] = std::async(std::launch::async, [&, i] {
                const std::string &name = names[i].empty() ? defaultLayers()[i] : names[i];
                std::optional<LayerImages> layer;
                if (disk) {
                    try {
                        layer = photographicLayer(assetRoot / "materials" / name, layerSize, name);
                    } catch (const std::exception &error) {
                        std::fprintf(stderr, "[york] terrain layer '%s' failed to load: %s\n", name.c_str(), error.what());
                    }
                }
                if (!layer)
                    layer = proceduralLayer(i, layerSize, name);
                layer->meta.material = name;
                layer->meta.triplanar = i == Rock || i == Cliff;
                return std::move(*layer);
            });
        }

        const std::uint32_t cell = cellFor(layerSize);
        Built built;
        built.layerSize = layerSize;
        types::ImageData albedo = blank(cell * kColumns, "TerrainAlbedoAtlas");
        albedo.height = cell * kRows;
        albedo.rgbaPixels.assign(static_cast<std::size_t>(albedo.width) * albedo.height * 4u, 0u);
        types::ImageData normal = albedo;
        normal.name = "TerrainNormalAtlas";
        types::ImageData orm = albedo;
        orm.name = "TerrainOrmAtlas";
        for (std::uint32_t i = 0; i < kLayers; ++i) {
            LayerImages layer = work[i].get();
            packCell(layer.albedo, albedo, i);
            packCell(layer.normal, normal, i);
            packCell(layer.orm, orm, i);
            built.layers[i] = std::move(layer.meta);
        }

        types::VisualAssetBundle &bundle = built.bundle;
        bundle.name = "Terrain surface";
        // The shader wraps inside the cells itself; clamping keeps the
        // atlas's outer edge from filtering in the opposite side.
        bundle.samplers.push_back({.wrapS = types::TextureWrap::ClampToEdge, .wrapT = types::TextureWrap::ClampToEdge});
        bundle.images.push_back(std::move(albedo));
        bundle.images.push_back(std::move(orm));
        bundle.images.push_back(std::move(normal));
        for (std::uint32_t i = 0; i < 3u; ++i)
            bundle.textures.push_back({.imageIndex = i, .samplerIndex = 0u});
        types::SceneMaterialData material;
        material.name = "TerrainSurface";
        material.baseColorTextureIndex = 0u;
        material.metallicRoughnessTextureIndex = 1u;
        material.normalMapTextureIndex = 2u;
        material.metallicFactor = 0.0f;
        material.roughnessFactor = 1.0f;
        material.occlusionStrength = 1.0f;
        material.porosity = 0.85f;
        material.terrainLayers = shaderParams(built.layers, layerSize);
        bundle.materials.push_back(std::move(material));
        return built;
    }
}
