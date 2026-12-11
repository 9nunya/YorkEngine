#include "engine/render/landscape.hxx"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <string>
#include <tuple>
#include <utility>

#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include "engine/core/instance.hxx"
#include "engine/core/world/world.hxx"
#include "engine/render/landscape_instances.hxx"
#include "engine/render/pbr_material_store.hxx"

namespace york::engine {
    namespace {
        constexpr int kChunksPerSide = 8;

        template <typename T>
        void erase(std::vector<T *> &list, Instance &instance) {
            std::erase_if(list, [&](T *item) { return static_cast<Instance *>(item) == &instance; });
        }

        [[nodiscard]] uint32_t hash(uint32_t x) {
            x ^= x >> 16;
            x *= 0x7feb352dU;
            x ^= x >> 15;
            x *= 0x846ca68bU;
            x ^= x >> 16;
            return x;
        }
        [[nodiscard]] uint32_t hash2(const int x, const int y, const uint32_t seed) {
            return hash(static_cast<uint32_t>(x) * 0x8da6b343U ^ hash(static_cast<uint32_t>(y) * 0xd8163841U ^ seed));
        }
        [[nodiscard]] float unit(const uint32_t h) { return static_cast<float>(h & 0xffffffU) / 16777215.0f; }

        // Smooth value noise in 0..1.
        [[nodiscard]] float valueNoise(const float x, const float y, const uint32_t seed) {
            const int ix = static_cast<int>(std::floor(x));
            const int iy = static_cast<int>(std::floor(y));
            float fx = x - static_cast<float>(ix);
            float fy = y - static_cast<float>(iy);
            fx = fx * fx * (3.0f - 2.0f * fx);
            fy = fy * fy * (3.0f - 2.0f * fy);
            const float a = unit(hash2(ix, iy, seed));
            const float b = unit(hash2(ix + 1, iy, seed));
            const float c = unit(hash2(ix, iy + 1, seed));
            const float d = unit(hash2(ix + 1, iy + 1, seed));
            return glm::mix(glm::mix(a, b, fx), glm::mix(c, d, fx), fy);
        }
        // Tileable when x and y wrap at `period` (an integer).
        [[nodiscard]] float tiledNoise(const float x, const float y, const int period, const uint32_t seed) {
            const int ix = static_cast<int>(std::floor(x));
            const int iy = static_cast<int>(std::floor(y));
            float fx = x - static_cast<float>(ix);
            float fy = y - static_cast<float>(iy);
            fx = fx * fx * (3.0f - 2.0f * fx);
            fy = fy * fy * (3.0f - 2.0f * fy);
            const auto at = [&](const int cx, const int cy) {
                return unit(hash2(((cx % period) + period) % period, ((cy % period) + period) % period, seed));
            };
            return glm::mix(glm::mix(at(ix, iy), at(ix + 1, iy), fx), glm::mix(at(ix, iy + 1), at(ix + 1, iy + 1), fx), fy);
        }
        [[nodiscard]] float fbm(float x, float y, const uint32_t seed, const int octaves) {
            float sum = 0.0f, amplitude = 0.5f, total = 0.0f;
            for (int octave = 0; octave < octaves; ++octave) {
                sum += valueNoise(x, y, seed + static_cast<uint32_t>(octave) * 977U) * amplitude;
                total += amplitude;
                x *= 2.07f;
                y *= 2.07f;
                amplitude *= 0.5f;
            }
            return sum / total;
        }

        [[nodiscard]] float smooth(const float low, const float high, const float x) {
            const float t = std::clamp((x - low) / (high - low), 0.0f, 1.0f);
            return t * t * (3.0f - 2.0f * t);
        }

        [[nodiscard]] glm::vec3 srgbToLinear(const glm::vec3 c) { return glm::pow(glm::max(c, 0.0f), glm::vec3{2.2f}); }

        [[nodiscard]] uint8_t byte(const float value) {
            return static_cast<uint8_t>(std::clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f);
        }

        struct Frustum {
            std::array<glm::vec4, 4> planes;
            explicit Frustum(const glm::mat4 &m) {
                const glm::vec4 row0{m[0][0], m[1][0], m[2][0], m[3][0]};
                const glm::vec4 row1{m[0][1], m[1][1], m[2][1], m[3][1]};
                const glm::vec4 row3{m[0][3], m[1][3], m[2][3], m[3][3]};
                planes = {row3 + row0, row3 - row0, row3 + row1, row3 - row1};
                for (glm::vec4 &plane : planes)
                    plane /= std::max(glm::length(glm::vec3{plane}), 1.0e-6f);
            }
            // The side planes only: the far distance is each system's own.
            [[nodiscard]] bool sees(const glm::vec3 centre, const float radius) const {
                for (const glm::vec4 &plane : planes)
                    if (glm::dot(glm::vec3{plane}, centre) + plane.w < -radius)
                        return false;
                return true;
            }
        };

        [[nodiscard]] TerrainInstance *terrainOf(const Instance &instance) {
            return dynamic_cast<TerrainInstance *>(instance.parent());
        }

        // A blade: a tapered, curved strip from the root (y=0) to the tip
        // (y=1), double sided. uv.y runs root to tip.
        void appendBlade(types::MeshData &mesh, const glm::vec2 base, const float yaw, const float lean,
                         const float height, const float width, const int segments = 3) {
            const glm::vec3 across{std::cos(yaw), 0.0f, std::sin(yaw)};
            const glm::vec3 facing{-across.z, 0.0f, across.x};
            // Blades lean outward from the clump's centre, more toward the tip.
            const glm::vec2 outward2 = glm::length(base) > 1e-4f ? glm::normalize(base) : glm::vec2{facing.x, facing.z};
            const glm::vec3 outward{outward2.x, 0.0f, outward2.y};
            const auto first = static_cast<uint32_t>(mesh.vertices.size());
            for (int i = 0; i <= segments; ++i) {
                const float t = static_cast<float>(i) / static_cast<float>(segments);
                const float bend = lean * t * t;
                const glm::vec3 centre = glm::vec3{base.x, 0.0f, base.y} + (facing * 0.6f + outward * 0.8f) * bend +
                                         glm::vec3{0.0f, t * height * (1.0f - 0.25f * lean * t), 0.0f};
                const float halfWidth = width * 0.5f * (1.0f - t * 0.9f);
                // Lit mostly like the ground: blades read as a soft carpet
                // rather than flickering cards.
                const glm::vec3 normal = glm::normalize(facing * 0.3f + glm::vec3{0.0f, 1.0f, 0.0f});
                const glm::vec4 tangent{across, 1.0f};
                mesh.vertices.emplace_back(centre - across * halfWidth, normal, glm::vec2{0.0f, t}, tangent);
                mesh.vertices.emplace_back(centre + across * halfWidth, normal, glm::vec2{1.0f, t}, tangent);
            }
            for (int i = 0; i < segments; ++i) {
                const uint32_t a = first + static_cast<uint32_t>(i) * 2;
                mesh.indices.insert(mesh.indices.end(), {a, a + 1, a + 3, a, a + 3, a + 2});
            }
        }

        struct ClumpShape {
            int blades;
            float radius;
            float width;
            float minHeight;
            float lean;
            int segments;
        };

        // A clump of blades about 1 unit tall: scaled per instance.
        [[nodiscard]] types::MeshData makeClump(const ClumpShape shape, const uint32_t seed) {
            types::MeshData mesh;
            for (int i = 0; i < shape.blades; ++i) {
                const uint32_t s = seed + static_cast<uint32_t>(i) * 8U;
                const float r = std::sqrt(unit(hash(s))) * shape.radius;
                const float a = unit(hash(s + 1U)) * glm::two_pi<float>();
                const float yaw = unit(hash(s + 2U)) * glm::two_pi<float>();
                const float h = shape.minHeight + (1.0f - shape.minHeight) * unit(hash(s + 3U));
                const float lean = shape.lean * (0.4f + 0.9f * unit(hash(s + 4U)));
                const float width = shape.width * (0.7f + 0.6f * unit(hash(s + 5U)));
                appendBlade(mesh, {r * std::cos(a), r * std::sin(a)}, yaw, lean, h, width, shape.segments);
            }
            mesh.primitives = {{.firstIndex = 0, .indexCount = static_cast<uint32_t>(mesh.indices.size()), .materialIndex = 0}};
            return mesh;
        }

        // Flower heads: a few small crossed petal cards at the top of stems
        // laid out like makeClump(stems) so stem and head instances match.
        [[nodiscard]] types::MeshData makeFlowerHeads(const int stems, const float radius, const uint32_t seed) {
            types::MeshData mesh;
            for (int i = 0; i < stems; ++i) {
                const uint32_t s = seed + static_cast<uint32_t>(i) * 8U;
                const float r = std::sqrt(unit(hash(s))) * radius;
                const float a = unit(hash(s + 1U)) * glm::two_pi<float>();
                const float h = 0.75f + 0.25f * unit(hash(s + 3U));
                const glm::vec3 top{r * std::cos(a), h, r * std::sin(a)};
                const float size = 0.09f + 0.05f * unit(hash(s + 6U));
                for (int card = 0; card < 3; ++card) {
                    const float yaw = static_cast<float>(card) * glm::pi<float>() / 3.0f + unit(hash(s + 7U));
                    const glm::vec3 u{std::cos(yaw) * size, 0.0f, std::sin(yaw) * size};
                    const glm::vec3 v{0.0f, size * 0.8f, 0.0f};
                    const glm::vec3 normal{0.0f, 1.0f, 0.0f};
                    const glm::vec4 tangent{glm::normalize(u), 1.0f};
                    const auto first = static_cast<uint32_t>(mesh.vertices.size());
                    mesh.vertices.emplace_back(top - u - v * 0.3f, normal, glm::vec2{0.0f, 0.0f}, tangent);
                    mesh.vertices.emplace_back(top + u - v * 0.3f, normal, glm::vec2{1.0f, 0.0f}, tangent);
                    mesh.vertices.emplace_back(top + u + v, normal, glm::vec2{1.0f, 1.0f}, tangent);
                    mesh.vertices.emplace_back(top - u + v, normal, glm::vec2{0.0f, 1.0f}, tangent);
                    mesh.indices.insert(mesh.indices.end(), {first, first + 1, first + 2, first, first + 2, first + 3});
                }
                // A flat rosette facing up.
                const glm::vec3 u{size, 0.0f, 0.0f}, w{0.0f, 0.0f, size};
                const auto first = static_cast<uint32_t>(mesh.vertices.size());
                const glm::vec4 tangent{1.0f, 0.0f, 0.0f, 1.0f};
                const glm::vec3 up{0.0f, 1.0f, 0.0f};
                const glm::vec3 c = top + glm::vec3{0.0f, size * 0.25f, 0.0f};
                mesh.vertices.emplace_back(c - u - w, up, glm::vec2{0.0f, 0.0f}, tangent);
                mesh.vertices.emplace_back(c + u - w, up, glm::vec2{1.0f, 0.0f}, tangent);
                mesh.vertices.emplace_back(c + u + w, up, glm::vec2{1.0f, 1.0f}, tangent);
                mesh.vertices.emplace_back(c - u + w, up, glm::vec2{0.0f, 1.0f}, tangent);
                mesh.indices.insert(mesh.indices.end(), {first, first + 1, first + 2, first, first + 2, first + 3});
            }
            mesh.primitives = {{.firstIndex = 0, .indexCount = static_cast<uint32_t>(mesh.indices.size()), .materialIndex = 1}};
            return mesh;
        }

        [[nodiscard]] uint64_t tileKey(const glm::ivec2 key) {
            return (static_cast<uint64_t>(static_cast<uint32_t>(key.x)) << 32) | static_cast<uint32_t>(key.y);
        }
    }

    Landscape::Landscape(World &world) : world_{world} {
        // DescendantAdded fires once per (parent, descendant) pair of an
        // added subtree, so each event tracks just its own Instance.
        added_ = world_.DescendantAdded.connect([this](Instance *, Instance *descendant) {
            if (descendant != nullptr) track(*descendant);
        });
        removing_ = world_.DescendantRemoving.connect([this](Instance *, Instance *descendant) {
            if (descendant != nullptr) untrack(*descendant);
        });
        for (Instance *descendant : world_.descendants())
            track(*descendant);
    }

    Landscape::~Landscape() {
        added_.disconnect();
        removing_.disconnect();
    }

    void Landscape::setGpu(Uploader upload, Releaser release, ModelSource models) {
        upload_ = std::move(upload);
        release_ = std::move(release);
        models_ = std::move(models);
    }

    void Landscape::forgetModels() { treeModels_.clear(); }

    void Landscape::setFoliageLodScale(float scale) {
        if (const char *env = std::getenv("YORK_FOLIAGE_SCALE")) {
            try { scale = std::stof(env); } catch (...) {}
        }
        foliageLodScale_ = std::clamp(scale, 0.1f, 1.0f);
    }

    void Landscape::setTerrainDetailScale(float scale) {
        if (const char *env = std::getenv("YORK_TERRAIN_DETAIL")) {
            try { scale = std::stof(env); } catch (...) {}
        }
        terrainDetailScale_ = std::clamp(scale, 0.1f, 1.0f);
    }

    void Landscape::track(Instance &instance) {
        const auto add = [](auto &list, auto *item) {
            if (std::ranges::find(list, item) == list.end()) list.push_back(item);
        };
        if (auto *terrain = dynamic_cast<TerrainInstance *>(&instance)) add(terrains_, terrain);
        else if (auto *forest = dynamic_cast<ForestInstance *>(&instance)) add(forests_, forest);
        else if (auto *grass = dynamic_cast<GrassInstance *>(&instance)) add(grasses_, grass);
    }

    void Landscape::untrack(Instance &instance) {
        // Membership was found by address: static casts stay valid even if
        // this runs while the Instance is being torn down.
        if (std::ranges::find(terrains_, &instance) != terrains_.end()) {
            erase(terrains_, instance);
            const auto *terrain = static_cast<const TerrainInstance *>(static_cast<const Instance *>(&instance));
            if (const auto found = terrainGpu_.find(terrain); found != terrainGpu_.end()) {
                releaseTerrain(found->second);
                if (release_ && found->second.surface.bundle != 0)
                    release_(std::move(found->second.surface));
                terrainGpu_.erase(found);
            }
        }
        erase(forests_, instance);
        if (std::ranges::find(grasses_, &instance) != grasses_.end()) {
            erase(grasses_, instance);
            grassState_.erase(static_cast<const GrassInstance *>(static_cast<const Instance *>(&instance)));
        }
    }

    void Landscape::releaseTerrain(TerrainGpu &gpu) {
        if (release_ && gpu.handles.bundle != 0)
            release_(std::move(gpu.handles));
        gpu.handles = {};
        gpu.chunks.clear();
    }

    void Landscape::ensureSurface(const TerrainInstance &terrain, TerrainGpu &gpu) {
        // A finished photographic build replaces what is drawn.
        if (gpu.pending && gpu.pending->wait_for(std::chrono::seconds{0}) == std::future_status::ready) {
            try {
                TerrainSurface::Built built = gpu.pending->get();
                render::SceneAssetHandles handles = upload_(built.bundle);
                if (!handles.materials.empty()) {
                    if (gpu.surface.bundle != 0 && release_)
                        release_(std::move(gpu.surface));
                    gpu.surface = std::move(handles);
                    gpu.material = gpu.surface.materials.front();
                    gpu.layers = gpu.pendingLayers;
                }
            } catch (const std::exception &error) {
                std::fprintf(stderr, "[york] terrain surface failed: %s\n", error.what());
            }
            gpu.pending.reset();
        }
        if (gpu.pending || (gpu.material && gpu.surfaceVersion == terrain.surfaceVersion()))
            return;
        gpu.surfaceVersion = terrain.surfaceVersion();
        const TerrainSurface::LayerNames names = terrain.layerMaterials();
        if (!gpu.material) {
            // Something to draw at once: the procedural layers, small.
            TerrainSurface::Built stand = TerrainSurface::build({}, names, 256u, false);
            gpu.surface = upload_(stand.bundle);
            if (!gpu.surface.materials.empty()) {
                gpu.material = gpu.surface.materials.front();
                gpu.layers = names;
            }
        }
        if (!assetRoot_)
            assetRoot_ = PbrMaterialStore::locateAssetRoot();
        if (!assetRoot_->empty()) {
            gpu.pendingLayers = names;
            gpu.pending = std::async(std::launch::async, [root = *assetRoot_, names] {
                return TerrainSurface::build(root, names, TerrainSurface::configuredLayerSize(), true);
            });
        }
    }

    void Landscape::buildTerrain(const TerrainInstance &terrain, TerrainGpu &gpu) {
        // The old chunks, textures and material are freed once no frame in
        // flight draws them.
        releaseTerrain(gpu);
        gpu.version = terrain.version();
        gpu.builtFrame = frame_;
        const std::vector<float> &heights = terrain.heights();
        const int n = terrain.resolution();
        const float size = terrain.size();
        const float relief = std::max(terrain.height(), 1.0f);
        // Mesh density is the authored resolution scaled by terrainDetailScale_
        // (<= 1), then rounded up to a whole number of chunks per side so chunk
        // edges still align and share vertices (no cracks). The authored height
        // field is bilinearly resampled onto this coarser grid, so the broad
        // shape and sculpt survive while the triangle count falls with the
        // square of the scale -- the lever on the geometry-bound terrain cost.
        const int cellsFull = n - 1;
        int cellsEff = std::max(kChunksPerSide,
                                static_cast<int>(std::lround(cellsFull * terrainDetailScale_)));
        cellsEff = ((cellsEff + kChunksPerSide - 1) / kChunksPerSide) * kChunksPerSide;
        cellsEff = std::min(cellsEff, cellsFull); // never finer than authored
        const float toFull = static_cast<float>(cellsFull) / static_cast<float>(cellsEff);
        const float spacing = size / static_cast<float>(cellsEff);
        // Bilinear sample of the authored heights at an effective grid node.
        const auto heightAt = [&](const int ex, const int ez) {
            const float fx = std::clamp(static_cast<float>(ex) * toFull, 0.0f, static_cast<float>(cellsFull));
            const float fz = std::clamp(static_cast<float>(ez) * toFull, 0.0f, static_cast<float>(cellsFull));
            const int x0 = static_cast<int>(fx), z0 = static_cast<int>(fz);
            const int x1 = std::min(x0 + 1, cellsFull), z1 = std::min(z0 + 1, cellsFull);
            const float tx = fx - static_cast<float>(x0), tz = fz - static_cast<float>(z0);
            const auto at = [&](int x, int z) {
                return heights[static_cast<std::size_t>(z) * n + static_cast<std::size_t>(x)];
            };
            return glm::mix(glm::mix(at(x0, z0), at(x1, z0), tx),
                            glm::mix(at(x0, z1), at(x1, z1), tx), tz);
        };
        const auto normalAt = [&](const int x, const int z) {
            const float dx = heightAt(x + 1, z) - heightAt(x - 1, z);
            const float dz = heightAt(x, z + 1) - heightAt(x, z - 1);
            return glm::normalize(glm::vec3{-dx, 2.0f * spacing, -dz});
        };

        types::VisualAssetBundle bundle;
        bundle.name = "Terrain";
        // The ground's look is the layered TerrainSurface material, bound per
        // chunk at draw time (see ensureSurface); this one only keeps the
        // meshes valid until it exists.
        types::SceneMaterialData material;
        material.name = "Terrain";
        material.metallicFactor = 0.0f;
        material.roughnessFactor = 0.92f;
        bundle.materials.push_back(std::move(material));
        const auto seed = static_cast<uint32_t>(terrain.seed()) * 31U + 5U;

        // Chunks share edge vertices, so there are no cracks.
        const int cells = cellsEff;
        for (int cz = 0; cz < kChunksPerSide; ++cz)
            for (int cx = 0; cx < kChunksPerSide; ++cx) {
                const int x0 = cells * cx / kChunksPerSide, x1 = cells * (cx + 1) / kChunksPerSide;
                const int z0 = cells * cz / kChunksPerSide, z1 = cells * (cz + 1) / kChunksPerSide;
                types::MeshData mesh;
                const int width = x1 - x0 + 1;
                glm::vec3 low{1.0e9f}, high{-1.0e9f};
                for (int z = z0; z <= z1; ++z)
                    for (int x = x0; x <= x1; ++x) {
                        const glm::vec3 p{-0.5f * size + static_cast<float>(x) * spacing, heightAt(x, z),
                                          -0.5f * size + static_cast<float>(z) * spacing};
                        const glm::vec3 normal = normalAt(x, z);
                        glm::vec3 tangent = glm::normalize(glm::vec3{1.0f, 0.0f, 0.0f} - normal * normal.x);
                        mesh.vertices.emplace_back(p, normal,
                                                   glm::vec2{static_cast<float>(x) / cells, static_cast<float>(z) / cells},
                                                   glm::vec4{tangent, 1.0f});
                        // Baked coverage the ground shader blends its layers
                        // by (slope it reads from the normal): r dry grass,
                        // g bare worn ground, b damp ground, a height 0..1.
                        const float h01 = std::clamp(p.y / relief, 0.0f, 1.0f);
                        const float patches = fbm(p.x / 60.0f, p.z / 60.0f, seed, 4);
                        const float worn = fbm(p.x / 14.0f, p.z / 14.0f, seed + 7U, 3);
                        const float damp = fbm(p.x / 38.0f, p.z / 38.0f, seed + 9U, 3);
                        mesh.vertices.back().color = {
                            std::clamp(smooth(0.55f, 0.85f, h01 + (patches - 0.5f) * 0.4f) * 0.7f +
                                           smooth(0.62f, 0.9f, 1.0f - patches) * 0.35f, 0.0f, 1.0f),
                            // Painted wear (trails) is the bare ground; with paint the
                            // scattered worn patches fade so they do not read as paths.
                            std::max(smooth(0.66f, 0.82f, worn) * (terrain.wearPaint().empty() ? 0.85f : 0.25f),
                                     terrain.wearAt(p.x, p.z) * (0.85f + 0.15f * worn)),
                            smooth(0.58f, 0.8f, damp) * (1.0f - 0.7f * h01),
                            h01};
                        low = glm::min(low, p);
                        high = glm::max(high, p);
                    }
                // Split each cell along the same diagonal as heightAt, wound
                // counter-clockwise seen from above.
                for (int z = 0; z < z1 - z0; ++z)
                    for (int x = 0; x < x1 - x0; ++x) {
                        const auto a = static_cast<uint32_t>(z * width + x);
                        const uint32_t b = a + 1;
                        const auto c = static_cast<uint32_t>(a + width);
                        const uint32_t d = c + 1;
                        mesh.indices.insert(mesh.indices.end(), {a, c, b, b, c, d});
                    }
                mesh.primitives = {{.firstIndex = 0, .indexCount = static_cast<uint32_t>(mesh.indices.size()), .materialIndex = 0}};
                // Chunks tile: their LODs must keep the shared edges fixed.
                mesh.lockLodBorders = true;
                bundle.meshes.push_back(std::move(mesh));
                gpu.chunks.push_back({.centre = (low + high) * 0.5f, .radius = glm::length(high - low) * 0.5f});
            }
        gpu.handles = upload_(bundle);
        const render::SceneAssetHandles &handles = gpu.handles;
        for (std::size_t i = 0; i < gpu.chunks.size() && i < handles.meshes.size(); ++i)
            gpu.chunks[i].mesh = handles.meshes[i];
        gpu.chunks.resize(std::min(gpu.chunks.size(), handles.meshes.size()));
    }

    const Landscape::TreeModel *Landscape::treeModel(const std::string &assetId) {
        if (const auto found = treeModels_.find(assetId); found != treeModels_.end()) {
            if (found->second.model)
                return &*found->second.model;
            // Not loadable yet (an id typed before its file was imported):
            // try again now and then rather than never.
            if (frame_ < found->second.retryFrame)
                return nullptr;
            treeModels_.erase(found);
        }
        const auto fail = [&]() -> const TreeModel * {
            treeModels_[assetId] = {.model = std::nullopt, .retryFrame = frame_ + 120};
            return nullptr;
        };
        std::optional<ModelData> data = models_ ? models_(assetId) : std::nullopt;
        if (!data)
            return fail();
        // "<variant>_LOD<n>..." names every part of every LOD.
        struct Part {
            std::size_t object;
            int lod;
        };
        std::map<std::string, std::vector<Part>> byVariant;
        for (std::size_t i = 0; i < data->objects.size(); ++i) {
            const std::string &name = data->objects[i].name;
            const std::size_t at = name.find("_LOD");
            if (at == std::string::npos || at + 4 >= name.size() || !std::isdigit(static_cast<unsigned char>(name[at + 4])))
                continue;
            const int lod = name[at + 4] - '0';
            if (lod > 3 || data->objects[i].meshIndex >= data->meshes.size() || data->objects[i].meshIndex >= data->bounds.size())
                continue;
            byVariant[name.substr(0, at)].push_back({i, lod});
        }
        // A file without LOD names: every mesh node is one LOD0 tree.
        if (byVariant.empty())
            for (std::size_t i = 0; i < data->objects.size(); ++i)
                if (data->objects[i].meshIndex < data->meshes.size() && data->objects[i].meshIndex < data->bounds.size())
                    byVariant[""].push_back({i, 0});

        TreeModel model;
        for (const auto &[variantName, parts] : byVariant) {
            TreeVariant variant;
            bool any = false;
            bool measured = false;
            for (int lod = 0; lod < 4; ++lod) {
                // The LOD's world extents, so it is centred on its trunk and
                // stands on the ground whatever its offset in the file.
                glm::vec3 low{1.0e9f}, high{-1.0e9f};
                bool present = false;
                for (const Part &part : parts) {
                    if (part.lod != lod)
                        continue;
                    const types::SceneObjectData &object = data->objects[part.object];
                    const auto &[bmin, bmax] = data->bounds[object.meshIndex];
                    for (int corner = 0; corner < 8; ++corner) {
                        const glm::vec3 local{corner & 1 ? bmax.x : bmin.x, corner & 2 ? bmax.y : bmin.y,
                                              corner & 4 ? bmax.z : bmin.z};
                        const glm::vec3 p{object.worldTransform * glm::vec4{local, 1.0f}};
                        low = glm::min(low, p);
                        high = glm::max(high, p);
                    }
                    present = true;
                }
                if (!present)
                    continue;
                const glm::mat4 ground = glm::translate(glm::mat4{1.0f}, {-(low.x + high.x) * 0.5f, -low.y, -(low.z + high.z) * 0.5f});
                for (const Part &part : parts)
                    if (part.lod == lod) {
                        const types::SceneObjectData &object = data->objects[part.object];
                        variant.lods[static_cast<std::size_t>(lod)].push_back(
                            {.mesh = data->meshes[object.meshIndex], .base = ground * object.worldTransform});
                    }
                if (!measured) {
                    variant.height = std::max(high.y - low.y, 0.1f);
                    measured = true;
                }
                any = true;
            }
            if (any)
                model.variants.push_back(std::move(variant));
        }
        if (model.variants.empty())
            return fail();
        auto &entry = treeModels_[assetId];
        entry.model = std::move(model);
        return &*entry.model;
    }

    void Landscape::ensureGrassMeshes() {
        if (grassMeshes_[Fine] || !upload_ || frame_ < grassRetryFrame_)
            return;
        // A failed upload is retried later, not every frame.
        grassRetryFrame_ = frame_ + 120;
        types::VisualAssetBundle bundle;
        bundle.name = "Grass";
        // Root-to-tip shading: dark at the base (shadowed inside the sward),
        // lighter and a little yellow at the tip. The batch colour tints it.
        types::ImageData gradient{.name = "GrassGradient", .mimeType = "image/raw", .width = 4, .height = 64};
        gradient.rgbaPixels.resize(4 * 64 * 4);
        for (int y = 0; y < 64; ++y) {
            const float t = static_cast<float>(y) / 63.0f;
            const glm::vec3 c = glm::mix(glm::vec3{0.22f, 0.26f, 0.18f}, glm::vec3{0.95f, 1.0f, 0.78f}, std::pow(t, 0.7f));
            for (int x = 0; x < 4; ++x) {
                uint8_t *out = &gradient.rgbaPixels[(static_cast<std::size_t>(y) * 4 + x) * 4];
                out[0] = byte(c.r);
                out[1] = byte(c.g);
                out[2] = byte(c.b);
                out[3] = 255;
            }
        }
        bundle.images.push_back(std::move(gradient));
        // A petal disc with a darker, warmer centre; cut out by alpha.
        constexpr int petal = 32;
        types::ImageData petals{.name = "FlowerPetals", .mimeType = "image/raw", .width = petal, .height = petal};
        petals.rgbaPixels.resize(petal * petal * 4);
        for (int y = 0; y < petal; ++y)
            for (int x = 0; x < petal; ++x) {
                const glm::vec2 p = (glm::vec2{static_cast<float>(x), static_cast<float>(y)} + 0.5f) / static_cast<float>(petal) * 2.0f - 1.0f;
                const float r = glm::length(p);
                const float angle = std::atan2(p.y, p.x);
                const float edge = 0.78f + 0.2f * std::cos(angle * 5.0f);
                const glm::vec3 c = r < 0.28f ? glm::vec3{0.95f, 0.75f, 0.2f} : glm::vec3{1.0f};
                uint8_t *out = &petals.rgbaPixels[(static_cast<std::size_t>(y) * petal + x) * 4];
                out[0] = byte(c.r);
                out[1] = byte(c.g);
                out[2] = byte(c.b);
                out[3] = r < edge ? 255 : 0;
            }
        bundle.images.push_back(std::move(petals));
        bundle.samplers.push_back({.wrapS = types::TextureWrap::ClampToEdge, .wrapT = types::TextureWrap::ClampToEdge});
        bundle.textures.push_back({.imageIndex = 0, .samplerIndex = 0});
        bundle.textures.push_back({.imageIndex = 1, .samplerIndex = 0});
        types::SceneMaterialData blades;
        blades.name = "Grass";
        blades.baseColorTextureIndex = 0;
        blades.metallicFactor = 0.0f;
        blades.roughnessFactor = 0.75f;
        blades.doubleSided = true;
        // Opaque (no discard: keeps hidden-surface removal fast over
        // millions of blades) but transmitting like foliage.
        blades.foliage = true;
        bundle.materials.push_back(blades);
        types::SceneMaterialData flowers = blades;
        flowers.name = "Flowers";
        flowers.baseColorTextureIndex = 1;
        flowers.alphaMode = types::MaterialAlphaMode::Mask;
        flowers.alphaCutoff = 0.5f;
        flowers.roughnessFactor = 0.6f;
        bundle.materials.push_back(flowers);

        constexpr uint32_t flowerSeed = 303U;
        constexpr int flowerStems = 5;
        // Wide blades: fewer thin cards reading as a soft carpet that actually
        // covers the ground, rather than a sparse fringe you see between. Wider
        // blades also mean less of the alpha-masked overdraw that costs the
        // grass pass, so coverage and speed pull the same way.
        bundle.meshes.push_back(makeClump({.blades = 30, .radius = 0.2f, .width = 0.05f, .minHeight = 0.45f,
                                           .lean = 0.35f, .segments = 3}, 101U));
        bundle.meshes.push_back(makeClump({.blades = 14, .radius = 0.14f, .width = 0.075f, .minHeight = 0.6f,
                                           .lean = 0.45f, .segments = 4}, 202U));
        bundle.meshes.push_back(makeClump({.blades = flowerStems, .radius = 0.12f, .width = 0.01f, .minHeight = 0.75f,
                                           .lean = 0.0f, .segments = 2}, flowerSeed));
        bundle.meshes.push_back(makeClump({.blades = 12, .radius = 0.3f, .width = 0.13f, .minHeight = 0.5f,
                                           .lean = 0.4f, .segments = 2}, 404U));
        bundle.meshes.push_back(makeFlowerHeads(flowerStems, 0.12f, flowerSeed));
        // Mid detail: half the blades, two segments, wider, the same height
        // convention -- 56 triangles where the fine clump has 180.
        bundle.meshes.push_back(makeClump({.blades = 14, .radius = 0.2f, .width = 0.08f, .minHeight = 0.5f,
                                           .lean = 0.35f, .segments = 2}, 505U));
        const render::SceneAssetHandles handles = upload_(bundle);
        if (handles.meshes.size() < 6)
            return;
        for (uint32_t kind = 0; kind < kGrassKinds; ++kind)
            grassMeshes_[kind] = handles.meshes[kind];
        flowerHeads_ = handles.meshes[4];
        grassMid_ = handles.meshes[5];
    }

    // One tile of a world-anchored jittered grid: clumps never move as the
    // camera does, so tiles can be cached. Patches of short fine grass,
    // taller tussocks, tint and wildflowers come from low-frequency noise.
    void Landscape::stainTile(GrassTile &tile, const glm::ivec2 key, const GrassInstance &grass) {
        const bool reset = tile.stainEpoch != grass.stainEpoch();
        if (!reset && tile.stainSerial == grass.stainSerial())
            return;
        const uint32_t after = reset ? 0U : tile.stainSerial;
        tile.stainSerial = grass.stainSerial();
        tile.stainEpoch = grass.stainEpoch();
        const glm::vec2 low = glm::vec2{key} * kGrassTile;
        const glm::vec2 high = low + kGrassTile;
        // Blood rides in the tint's upper byte (render::GrassClump::tint).
        const auto bloodOf = [](const render::GrassClump &c) { return (c.tint >> 8U) & 0xFFU; };
        const auto stain = [&](std::vector<render::GrassClump> &list) {
            bool changed = false;
            if (reset)
                for (render::GrassClump &c : list)
                    if (bloodOf(c) != 0U) {
                        c.tint &= 0xFFU;
                        changed = true;
                    }
            for (const GrassInstance::Stain &s : grass.stains()) {
                if (s.serial <= after)
                    continue;
                // Only stains that reach into this tile.
                const glm::vec2 centre{s.position.x, s.position.z};
                const glm::vec2 nearest = glm::clamp(centre, low, high);
                if (glm::distance(nearest, centre) >= s.radius)
                    continue;
                for (render::GrassClump &c : list) {
                    const float distance = glm::distance(glm::vec2{c.positionYaw.x, c.positionYaw.z}, centre);
                    if (distance >= s.radius || std::abs(c.positionYaw.y - s.position.y) > 0.6f)
                        continue;
                    // Soaked at the middle, a fleck at the rim.
                    const float edge = 1.0f - distance / s.radius;
                    const uint32_t had = bloodOf(c);
                    const auto add = static_cast<uint32_t>(std::lround(255.0f * s.amount * edge * (0.5f + 0.5f * edge)));
                    const uint32_t now = std::min(255U, had + add);
                    if (now != had) {
                        c.tint = (c.tint & 0xFFU) | (now << 8U);
                        changed = true;
                    }
                }
            }
            return changed;
        };
        if (tile.nearBuilt) {
            bool changed = false;
            for (auto &list : tile.near)
                changed = stain(list) || changed;
            if (changed)
                tile.nearKey = ++nextGrassKey_;
        }
        if (tile.farBuilt && stain(tile.far))
            tile.farKey = ++nextGrassKey_;
    }

    void Landscape::buildGrassTile(const GrassInstance &grass, const TerrainInstance &terrain, const glm::ivec2 key,
                                   GrassTile &tile, const bool near) {
        const glm::vec2 origin = glm::vec2{key} * kGrassTile;
        const float half = terrain.size() * 0.5f;
        const float minSlopeY = std::cos(glm::radians(grass.maxSlope()));
        const float density = near ? grass.density() : std::min(grass.density() * 0.25f, kFarGrassDensity);
        if (density <= 0.0f) {
            (near ? tile.nearBuilt : tile.farBuilt) = true;
            return;
        }
        const float cell = 1.0f / std::sqrt(density);
        const auto seed = static_cast<uint32_t>(grass.seed()) * 977U + (near ? 0U : 0x9e37U);
        const int gx0 = static_cast<int>(std::floor(origin.x / cell));
        const int gz0 = static_cast<int>(std::floor(origin.y / cell));
        const int gx1 = static_cast<int>(std::floor((origin.x + kGrassTile) / cell));
        const int gz1 = static_cast<int>(std::floor((origin.y + kGrassTile) / cell));
        float low = 1.0e9f, high = -1.0e9f;
        for (int gz = gz0; gz <= gz1; ++gz)
            for (int gx = gx0; gx <= gx1; ++gx) {
                const uint32_t h = hash2(gx, gz, seed);
                const glm::vec2 p{(static_cast<float>(gx) + unit(h)) * cell, (static_cast<float>(gz) + unit(hash(h + 1U))) * cell};
                // Each clump belongs to the one tile that holds it.
                if (p.x < origin.x || p.y < origin.y || p.x >= origin.x + kGrassTile || p.y >= origin.y + kGrassTile)
                    continue;
                if (std::abs(p.x) > half || std::abs(p.y) > half)
                    continue;
                const glm::vec3 normal = terrain.normalAt(p.x, p.y);
                if (normal.y < minSlopeY)
                    continue;
                // Thinner where the ground starts to steepen.
                if (unit(hash(h + 9U)) > smooth(minSlopeY - 0.02f, minSlopeY + 0.12f, normal.y))
                    continue;
                // Trodden ground (the terrain's wear paint) is left bare, with
                // a ragged fringe where the wear fades out.
                if (const float wear = terrain.wearAt(p.x, p.y); wear > 0.0f &&
                    unit(hash(h + 12U)) < smooth(0.15f, 0.7f, wear))
                    continue;
                const float y = terrain.heightAt(p.x, p.y);
                const float tall = valueNoise(p.x / 9.0f, p.y / 9.0f, seed + 11U) * 0.65f +
                                   valueNoise(p.x / 2.5f, p.y / 2.5f, seed + 12U) * 0.35f;
                const float lush = valueNoise(p.x / 23.0f, p.y / 23.0f, seed + 13U);
                const float shade = valueNoise(p.x / 6.0f, p.y / 6.0f, seed + 14U);
                const bool tussock = tall > 0.62f;
                float size = grass.bladeHeight() * (0.6f + 0.55f * unit(hash(h + 2U))) * (0.55f + 0.9f * lush);
                if (tussock)
                    size *= 1.5f + 1.2f * smooth(0.62f, 0.9f, tall);
                // Tint class: dark, base, fresh, dry; coherent patches with a
                // little speckle so the borders are not hard lines.
                const float tintValue = shade * 0.75f + (1.0f - lush) * 0.45f + (unit(hash(h + 3U)) - 0.5f) * 0.3f;
                const auto tint = static_cast<uint32_t>(std::clamp(tintValue * 3.2f - 0.4f, 0.0f, 3.0f));
                const float yaw = unit(hash(h + 4U)) * glm::two_pi<float>();
                const float spread = cell * (near ? 2.6f : 2.2f) * (0.85f + 0.35f * unit(hash(h + 5U)));
                // Rank decides how far out the clump survives distance LOD.
                const render::GrassClump clump{.positionYaw = {p.x, y - 0.03f, p.y, yaw}, .spread = spread,
                                               .height = size, .rank = unit(hash(h + 10U)), .tint = tint};
                low = std::min(low, y);
                high = std::max(high, y + size);
                if (!near) {
                    tile.far.push_back(clump);
                    continue;
                }
                tile.near[tussock ? Tall : Fine].push_back(clump);
                // Wildflowers in drifts.
                const float drift = valueNoise(p.x / 7.0f, p.y / 7.0f, seed + 15U);
                if (grass.flowers() > 0.0f && drift > 0.6f &&
                    unit(hash(h + 6U)) < grass.flowers() * smooth(0.6f, 0.85f, drift)) {
                    const auto colour = static_cast<uint32_t>(valueNoise(p.x / 13.0f, p.y / 13.0f, seed + 16U) * 2.99f);
                    const float flowerHeight = grass.bladeHeight() * (1.0f + 0.6f * unit(hash(h + 7U)));
                    // Flower colours follow the four grass tints in the table.
                    tile.near[Flower].push_back({.positionYaw = {p.x, y - 0.02f, p.y, yaw * 1.7f},
                                                 .spread = flowerHeight, .height = flowerHeight,
                                                 .rank = unit(hash(h + 11U)), .tint = kGrassTints + colour});
                    high = std::max(high, y + flowerHeight);
                }
            }
        const auto byRank = [](const render::GrassClump &a, const render::GrassClump &b) { return a.rank < b.rank; };
        // A fresh list has none of the stains yet: they are all applied again.
        tile.stainEpoch = ~0U;
        if (near) {
            for (auto &list : tile.near)
                std::ranges::sort(list, byRank);
            tile.nearKey = ++nextGrassKey_;
        } else {
            std::ranges::sort(tile.far, byRank);
            tile.farKey = ++nextGrassKey_;
        }
        tile.low = std::min(tile.low, low);
        tile.high = std::max(tile.high, high);
        (near ? tile.nearBuilt : tile.farBuilt) = true;
    }

    void Landscape::build(const glm::mat4 &viewProjection, const glm::vec3 camera, std::vector<render::RenderItem> &items,
                          std::vector<render::InstanceBatch> &batches) {
        if (!upload_)
            return;
        ++frame_;
        const Frustum frustum{viewProjection};

        for (TerrainInstance *terrain : terrains_) {
            TerrainGpu &gpu = terrainGpu_[terrain];
            // While a property is being dragged the version changes every
            // frame: rebuild at most a few times a second.
            if (gpu.version != terrain->version() && (gpu.chunks.empty() || frame_ >= gpu.builtFrame + 15))
                buildTerrain(*terrain, gpu);
            ensureSurface(*terrain, gpu);
            for (const Chunk &chunk : gpu.chunks)
                if (frustum.sees(chunk.centre, chunk.radius))
                    items.push_back({.mesh = chunk.mesh, .materialOverride = gpu.material});
        }

        // Buckets are filled first and the batches made after, so the
        // spans never see a reallocation.
        struct Pending {
            std::size_t bucket;
            render::MeshId mesh;
            glm::vec4 color{1.0f};
            float windSway;
            float plantHeight;
            float flutter{0.0f};
            float swayFrequency{0.0f};
            bool castsShadows;
            uint32_t shadowCascades{0xFu};
            bool grassShader{false};
        };
        std::vector<Pending> pending;
        std::size_t used = 0;
        const auto bucket = [&]() -> std::size_t {
            if (used == buckets_.size())
                buckets_.emplace_back();
            buckets_[used].clear();
            return used++;
        };

        // A Terrain whose mesh is waiting out the rebuild debounce: its
        // vegetation keeps what it has rather than regenerating the whole
        // heightfield every frame of a drag (and floating off the old mesh).
        const auto settling = [&](const TerrainInstance *terrain) {
            const auto found = terrainGpu_.find(terrain);
            return found != terrainGpu_.end() && found->second.version != terrain->version();
        };
        for (ForestInstance *forest : forests_) {
            if (forest->treeAsset().empty())
                continue;
            const TreeModel *model = treeModel(forest->treeAsset());
            if (model == nullptr)
                continue;
            const std::size_t variants = model->variants.size();
            // Per variant and LOD: the instances' root transforms.
            std::vector<std::array<std::vector<glm::mat4>, 4>> roots(variants);
            // Bands move by the foliage scale to the 0.7: pulled in all the
            // way, LOD2's solid canopy blobs show up a few metres away.
            const float bandScale = std::pow(foliageLodScale_, 0.7f);
            const float limits[3] = {forest->lod1Distance() * bandScale,
                                     forest->lod2Distance() * bandScale,
                                     // Billboards by the full scale (never inside LOD2's
                                     // start): the far field is most of the trees.
                                     std::max(forest->billboardDistance() * foliageLodScale_,
                                              forest->lod2Distance() * bandScale)};
            // The far field (thousands of LOD2 trees and billboards) is most of
            // the tree cost once the bands are pulled in, so the foliage scale
            // shortens the draw distance too -- but by its square root, and
            // never below half, so the horizon thins rather than ends.
            const float drawScale = std::max(std::sqrt(foliageLodScale_), 0.5f);
            const float drawDistance = forest->drawDistance() * drawScale;
            const float draw2 = drawDistance * drawDistance;
            const TerrainInstance *forestTerrain = terrainOf(*forest);
            const std::vector<ForestInstance::Tree> &trees =
                forestTerrain != nullptr && settling(forestTerrain) ? forest->placedTrees() : forest->trees();
            for (const ForestInstance::Tree &tree : trees) {
                const glm::vec3 offset = tree.position - camera;
                const float distance2 = glm::dot(offset, offset);
                if (distance2 > draw2)
                    continue;
                const TreeVariant &variant = model->variants[tree.variant % variants];
                const float height = variant.height * tree.scale;
                if (!frustum.sees(tree.position + glm::vec3{0.0f, height * 0.5f, 0.0f}, height * 0.6f))
                    continue;
                const float distance = std::sqrt(distance2);
                int band = 0;
                while (band < 3 && distance >= limits[band])
                    ++band;
                // The most detailed LOD the file has at or past this band,
                // else the nearest coarser one.
                int lod = band;
                while (lod > 0 && variant.lods[static_cast<std::size_t>(lod)].empty())
                    --lod;
                if (variant.lods[static_cast<std::size_t>(lod)].empty())
                    for (lod = band; lod < 4 && variant.lods[static_cast<std::size_t>(lod)].empty(); ++lod) {}
                if (lod > 3)
                    continue;
                glm::mat4 root = glm::translate(glm::mat4{1.0f}, tree.position);
                root = glm::rotate(root, tree.yaw, {0.0f, 1.0f, 0.0f});
                root = glm::scale(root, glm::vec3{tree.scale});
                roots[tree.variant % variants][static_cast<std::size_t>(lod)].push_back(root);
            }
            const float meanScale = 0.5f * (forest->minScale() + forest->maxScale());
            for (std::size_t v = 0; v < variants; ++v) {
                const float plantHeight = model->variants[v].height * meanScale;
                for (int lod = 0; lod < 4; ++lod) {
                    const std::vector<glm::mat4> &list = roots[v][static_cast<std::size_t>(lod)];
                    if (list.empty())
                        continue;
                    for (const TreePart &part : model->variants[v].lods[static_cast<std::size_t>(lod)]) {
                        const std::size_t index = bucket();
                        std::vector<glm::mat4> &transforms = buckets_[index];
                        transforms.reserve(list.size());
                        for (const glm::mat4 &root : list)
                            transforms.push_back(root * part.base);
                        // Billboards have no branches to shake.
                        pending.push_back({.bucket = index, .mesh = part.mesh, .windSway = forest->windSway(),
                                           .plantHeight = plantHeight,
                                           .flutter = lod < 3 ? forest->leafFlutter() : 0.0f,
                                           .swayFrequency = 2.2f / std::sqrt(std::max(plantHeight, 1.0f)),
                                           .castsShadows = lod < 2,
                                           // Scaled foliage: the near (full-detail) trees only
                                           // into the two near cascades (10 / 30 m) where their
                                           // shadows land, LOD1 only into the outer three.
                                           .shadowCascades = foliageLodScale_ >= 0.999f ? 0xFu
                                                             : lod == 0 ? 0x3u : 0xEu,
                                           // Far trees take the lean foliage shader once the
                                           // foliage scale is turned down (stock look otherwise).
                                           .grassShader = lod >= 2 && foliageLodScale_ < 0.999f});
                    }
                }
            }
        }

        // Grass: the visible tiles' resident clump lists, thinned by distance
        // (a rank-sorted prefix here, per clump in the vertex shader) and
        // emitted kind by kind so the renderer binds each mesh once per run.
        // Tints and trampling go to the frame uniforms, not the clumps, so a
        // tile is uploaded once and never again until it is rebuilt.
        std::vector<render::InstanceBatch> grassBatches;
        std::vector<GrassInstance::Interaction> touches;
        bool grassTinted = false;
        for (GrassInstance *grass : grasses_) {
            const TerrainInstance *terrain = terrainOf(*grass);
            if (terrain == nullptr)
                continue;
            ensureGrassMeshes();
            if (!grassMeshes_[Fine] || !grassMid_)
                break;
            GrassState &state = grassState_[grass];
            const bool terrainSettling = settling(terrain);
            if (!terrainSettling && (state.grassVersion != grass->version() || state.terrainVersion != terrain->version() ||
                             state.terrain != terrain)) {
                state.tiles.clear();
                state.grassVersion = grass->version();
                state.terrainVersion = terrain->version();
                state.terrain = terrain;
            }
            const float radius = grass->radius();
            const float nearRadius = std::min(radius * 0.5f, kMaxNearGrassRadius);
            const float tileHalfDiagonal = kGrassTile * 0.7072f;
            const int reach = static_cast<int>(std::ceil(radius / kGrassTile)) + 1;
            const glm::ivec2 centre{static_cast<int>(std::floor(camera.x / kGrassTile)),
                                    static_cast<int>(std::floor(camera.z / kGrassTile))};
            // Kept fraction at squared distance d2 for a list generated at
            // `generated` clumps per square metre: everything inside the full
            // radius, then a density falling as 1/d^2 (see kGrassLodBudget).
            const float density = std::max(grass->density(), 1.0e-3f);
            // The foliage scale shrinks the grass budget too (full-density
            // radius by its square root), the same knob as the tree bands.
            const float fullRadius2 = kGrassLodBudget * foliageLodScale_ / density;
            const float farScale = density / std::max(std::min(density * 0.25f, kFarGrassDensity), 1.0e-3f);
            const auto keepAt = [&](const float scale, const float distance2) {
                return std::clamp(scale * fullRadius2 / std::max(distance2, 1.0e-4f), kGrassMinKeep, 1.0f);
            };
            // Clumps of a rank-sorted list that a kept fraction draws.
            const auto prefix = [](const std::vector<render::GrassClump> &list, const float keep) {
                const auto end = std::ranges::partition_point(list, [&](const render::GrassClump &c) { return c.rank < keep; });
                return static_cast<uint32_t>(end - list.begin());
            };

            // Runs by draw: fine, tall (near detail), fine, tall (mid
            // detail), flower stems, flower heads, far.
            enum Run : std::size_t { FineNear, TallNear, FineMid, TallMid, Stems, Heads, FarRun, kRuns };
            struct Draw {
                const std::vector<render::GrassClump> *list;
                uint64_t key;
                uint32_t count;
                glm::vec4 bounds;
                bool shade;
            };
            std::array<std::vector<Draw>, kRuns> runs;
            const glm::vec2 eye{camera.x, camera.z};
            // Building a tile is the one expensive grass step (thousands of
            // clumps of noise and terrain lookups). Walking into a new row of
            // tiles must not build them all in one frame, so builds share a
            // per-frame budget, nearest first; a near tile still waiting is
            // drawn from its far list if that exists.
            struct Wanted {
                float distance;
                glm::ivec2 key;
                bool near;
            };
            std::vector<Wanted> wanted;
            for (int tz = centre.y - reach; tz <= centre.y + reach; ++tz)
                for (int tx = centre.x - reach; tx <= centre.x + reach; ++tx) {
                    const float distance = glm::length((glm::vec2{tx, tz} + 0.5f) * kGrassTile - eye);
                    if (distance - tileHalfDiagonal > radius)
                        continue;
                    const bool near = distance - tileHalfDiagonal < nearRadius;
                    const GrassTile &tile = state.tiles[tileKey({tx, tz})];
                    if (near ? !tile.nearBuilt : !tile.farBuilt)
                        wanted.push_back({distance, {tx, tz}, near});
                }
            if (!terrainSettling) {
                std::ranges::sort(wanted, {}, &Wanted::distance);
                float spent = 0.0f;
                for (const Wanted &build : wanted) {
                    const float cost = (build.near ? density : std::min(density * 0.25f, kFarGrassDensity)) *
                                       kGrassTile * kGrassTile;
                    if (spent > 0.0f && spent + cost > kGrassBuildBudget)
                        break;
                    spent += cost;
                    buildGrassTile(*grass, *terrain, build.key, state.tiles[tileKey(build.key)], build.near);
                }
            }
            for (int tz = centre.y - reach; tz <= centre.y + reach; ++tz)
                for (int tx = centre.x - reach; tx <= centre.x + reach; ++tx) {
                    const glm::vec2 middle = (glm::vec2{tx, tz} + 0.5f) * kGrassTile;
                    const float distance = glm::length(middle - eye);
                    if (distance - tileHalfDiagonal > radius)
                        continue;
                    GrassTile &tile = state.tiles[tileKey({tx, tz})];
                    stainTile(tile, {tx, tz}, *grass);
                    // Near and built, or else its far list stands in (if any).
                    const bool near = distance - tileHalfDiagonal < nearRadius && tile.nearBuilt;
                    if (!near && !tile.farBuilt)
                        continue;
                    if (tile.low > tile.high)
                        continue;
                    const glm::vec3 sphere{middle.x, (tile.low + tile.high) * 0.5f, middle.y};
                    const float sphereRadius = tileHalfDiagonal + (tile.high - tile.low) * 0.5f + 1.0f;
                    if (!frustum.sees(sphere, sphereRadius))
                        continue;
                    // The tile's nearest point decides how much of it can be
                    // kept; clumps further in are thinned per clump on the GPU.
                    const glm::vec2 lowCorner = glm::vec2{tx, tz} * kGrassTile;
                    const glm::vec2 closest = glm::clamp(eye, lowCorner, lowCorner + kGrassTile) - eye;
                    const float rise = std::clamp(camera.y, tile.low, tile.high) - camera.y;
                    const float nearest2 = glm::dot(closest, closest) + rise * rise;
                    // Wind sway and LOD widening reach past the tile's clumps.
                    const glm::vec4 bounds{sphere, sphereRadius + 2.0f};
                    // Keys per list: a tile's lists share its build, not a key.
                    const auto keyOf = [](const uint64_t built, const uint32_t kind) { return built * 4U + kind; };
                    if (near) {
                        if (tile.near[Fine].empty() && tile.near[Tall].empty() && tile.near[Flower].empty())
                            continue;
                        const float keep = keepAt(1.0f, nearest2);
                        const bool mid = nearest2 >= kGrassMidDistance * kGrassMidDistance;
                        const bool shade = nearest2 < kGrassShadowDistance * kGrassShadowDistance;
                        for (const GrassKind kind : {Fine, Tall}) {
                            const auto &list = tile.near[kind];
                            if (const uint32_t count = prefix(list, keep); count > 0)
                                runs[static_cast<std::size_t>(mid ? FineMid : FineNear) + kind].push_back(
                                    {&list, keyOf(tile.nearKey, kind), count, bounds, shade});
                        }
                        const auto &flowers = tile.near[Flower];
                        if (const uint32_t count = prefix(flowers, keep); count > 0) {
                            runs[Stems].push_back({&flowers, keyOf(tile.nearKey, Flower), count, bounds, false});
                            runs[Heads].push_back({&flowers, keyOf(tile.nearKey, Flower), count, bounds, false});
                        }
                    } else if (const uint32_t count = prefix(tile.far, keepAt(farScale, nearest2)); count > 0) {
                        runs[FarRun].push_back({&tile.far, keyOf(tile.farKey, Far), count, bounds, false});
                    }
                }
            // Forget tiles well out of range.
            std::erase_if(state.tiles, [&](const auto &entry) {
                const glm::ivec2 key{static_cast<int32_t>(entry.first >> 32), static_cast<int32_t>(entry.first & 0xffffffffU)};
                return std::abs(key.x - centre.x) > reach + 2 || std::abs(key.y - centre.y) > reach + 2;
            });

            // One tint table per frame: the first grass's colours.
            if (!grassTinted) {
                grassTinted = true;
                const glm::vec3 base = srgbToLinear(grass->color()) * 1.15f;
                grassFrame_.tints = {
                    glm::vec4{base * glm::vec3{0.8f, 0.92f, 0.85f}, 1.0f},
                    glm::vec4{base, 1.0f},
                    glm::vec4{base * glm::vec3{1.12f, 1.1f, 0.8f}, 1.0f},
                    glm::vec4{glm::mix(base, glm::vec3{0.62f, 0.5f, 0.2f} * 1.6f, 0.55f), 1.0f},
                    // Flower heads: white, yellow, violet, red.
                    glm::vec4{0.7f, 0.7f, 0.65f, 1.0f}, glm::vec4{0.8f, 0.55f, 0.06f, 1.0f},
                    glm::vec4{0.4f, 0.2f, 0.65f, 1.0f}, glm::vec4{0.7f, 0.16f, 0.14f, 1.0f},
                };
            }
            touches.insert(touches.end(), grass->interactions().begin(), grass->interactions().end());

            const float sway = grass->windSway();
            const float height = grass->bladeHeight();
            const glm::vec4 nearLod{fullRadius2, kGrassMinKeep, 1.0f, 0.0f};
            const glm::vec4 farLod{fullRadius2, kGrassMinKeep, farScale, 0.0f};
            const auto emit = [&](const Run run, const render::MeshId mesh, const float plantHeight, const float flutter,
                                  const glm::vec4 lod) {
                for (const Draw &draw : runs[run]) {
                    render::InstanceBatch batch;
                    batch.mesh = mesh;
                    batch.windSway = sway;
                    batch.plantHeight = plantHeight;
                    batch.flutter = flutter;
                    batch.swayFrequency = 1.1f;
                    // Grass shades only into the nearest cascade (the blades'
                    // own shadows at your feet), with the cheap clump.
                    batch.castsShadows = draw.shade;
                    batch.shadowCascades = 0x1u;
                    batch.grassShader = true;
                    batch.grassClumps = *draw.list;
                    batch.residentKey = draw.key;
                    batch.grassCount = draw.count;
                    batch.grassLod = lod;
                    batch.shadowMesh = *grassMid_;
                    batch.grassBounds = draw.bounds;
                    batch.grassFrame = &grassFrame_;
                    grassBatches.push_back(batch);
                }
            };
            emit(FineNear, *grassMeshes_[Fine], height, sway * 0.4f, nearLod);
            emit(TallNear, *grassMeshes_[Tall], height * 2.0f, sway * 0.5f, nearLod);
            emit(FineMid, *grassMid_, height, sway * 0.4f, nearLod);
            emit(TallMid, *grassMid_, height * 2.0f, sway * 0.5f, nearLod);
            // Stems green (tint 1), heads in each clump's flower colour.
            emit(Stems, *grassMeshes_[Flower], height * 1.3f, sway * 0.6f, nearLod + glm::vec4{0.0f, 0.0f, 0.0f, 1.0f});
            emit(Heads, *flowerHeads_, height * 1.3f, sway * 0.6f, nearLod);
            emit(FarRun, *grassMeshes_[Far], height, 0.0f, farLod);
        }
        // The presses nearest the camera, as many as the uniforms hold.
        std::ranges::sort(touches, {}, [&](const GrassInstance::Interaction &touch) {
            const glm::vec3 offset = touch.position - camera;
            return glm::dot(offset, offset);
        });
        grassFrame_.touchCount = static_cast<uint32_t>(std::min(touches.size(), render::GrassFrameData::kMaxTouches));
        for (uint32_t i = 0; i < grassFrame_.touchCount; ++i) {
            grassFrame_.touch[i] = glm::vec4{touches[i].position, std::max(touches[i].radius, 1.0e-3f)};
            grassFrame_.touchInfo[i] = glm::vec4{touches[i].pressure, touches[i].blood ? 1.0f : 0.0f, 0.0f, 0.0f};
        }

        for (const Pending &entry : pending)
            batches.push_back({
                .mesh = entry.mesh,
                .transforms = buckets_[entry.bucket],
                .color = entry.color,
                .windSway = entry.windSway,
                .plantHeight = entry.plantHeight,
                .flutter = entry.flutter,
                .swayFrequency = entry.swayFrequency,
                .castsShadows = entry.castsShadows,
                .shadowCascades = entry.shadowCascades,
                .grassShader = entry.grassShader,
            });
        batches.insert(batches.end(), grassBatches.begin(), grassBatches.end());
    }
}
