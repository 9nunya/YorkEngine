#include "engine/render/landscape.hxx"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>

#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include "assets/gltf_importer.hxx"
#include "engine/core/instance.hxx"
#include "engine/core/world/world.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/render/landscape_instances.hxx"
#include "engine/render/pbr_material_store.hxx"
#include "engine/render/part_instance.hxx"
#include "engine/render/vegetation_assets.hxx"

namespace york::engine {
    namespace vegetation {
        extern const unsigned char kMeadowGrass[];
        extern const std::size_t kMeadowGrassSize;
        extern const unsigned char kBermudaGrass[];
        extern const std::size_t kBermudaGrassSize;
        extern const unsigned char kCelandine[];
        extern const std::size_t kCelandineSize;
    }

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
        // (y=1), double sided. uv.y runs root to tip; uv1 = (this blade's
        // own random 0..1, root-to-tip) so the wind and the shading can give
        // every blade its own phase, stiffness and colour.
        void appendBlade(types::MeshData &mesh, const glm::vec2 base, const float yaw, const float lean,
                         const float height, const float width, const int segments, const float id) {
            const glm::vec3 across{std::cos(yaw), 0.0f, std::sin(yaw)};
            const glm::vec3 facing{-across.z, 0.0f, across.x};
            // Blades lean outward from the clump's centre, more toward the tip.
            const glm::vec2 outward2 = glm::length(base) > 1e-4f ? glm::normalize(base) : glm::vec2{facing.x, facing.z};
            const glm::vec3 outward{outward2.x, 0.0f, outward2.y};
            const glm::vec3 lean3 = facing * 0.6f + outward * 0.8f;
            const auto first = static_cast<uint32_t>(mesh.vertices.size());
            for (int i = 0; i <= segments; ++i) {
                const float t = static_cast<float>(i) / static_cast<float>(segments);
                const float bend = lean * t * t;
                const glm::vec3 centre = glm::vec3{base.x, 0.0f, base.y} + lean3 * bend +
                                         glm::vec3{0.0f, t * height * (1.0f - 0.25f * lean * t), 0.0f};
                // A grass leaf: full width most of the way, then a quick
                // point at the tip.
                const float halfWidth = width * 0.5f * (1.0f - 0.85f * t * t * t) * (t > 0.999f ? 0.15f : 1.0f);
                // The blade's own facing (across x along-blade), bent with it,
                // softened toward up so the sward still reads as one surface,
                // and folded along the midrib: each edge's normal turns out to
                // its side, so a blade catches light like a shallow V, not a card.
                const glm::vec3 along = lean3 * (2.0f * lean * t) +
                                        glm::vec3{0.0f, height * (1.0f - 0.5f * lean * t), 0.0f};
                glm::vec3 face = glm::cross(along, across);
                if (glm::dot(face, facing) < 0.0f) face = -face;
                face = glm::normalize(glm::normalize(face) * 0.75f + glm::vec3{0.0f, 0.45f, 0.0f});
                const glm::vec3 leftNormal = glm::normalize(face - across * 0.38f);
                const glm::vec3 rightNormal = glm::normalize(face + across * 0.38f);
                const glm::vec4 tangent{across, 1.0f};
                mesh.vertices.emplace_back(centre - across * halfWidth, leftNormal, glm::vec2{0.0f, t}, tangent);
                mesh.vertices.back().uv1 = {id, t};
                mesh.vertices.emplace_back(centre + across * halfWidth, rightNormal, glm::vec2{1.0f, t}, tangent);
                mesh.vertices.back().uv1 = {id, t};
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
                // Mostly upright, a few arching right over: squaring the
                // random keeps the droopers rare.
                const float bendiness = unit(hash(s + 4U));
                const float lean = shape.lean * (0.3f + 1.5f * bendiness * bendiness);
                const float width = shape.width * (0.65f + 0.7f * unit(hash(s + 5U)));
                appendBlade(mesh, {r * std::cos(a), r * std::sin(a)}, yaw, lean, h, width, shape.segments,
                            unit(hash(s + 6U)));
            }
            mesh.primitives = {{.firstIndex = 0, .indexCount = static_cast<uint32_t>(mesh.indices.size()), .materialIndex = 0}};
            return mesh;
        }

        // Imported plants have no per-blade id: give every connected part of
        // the mesh (a blade, a leaf, a petal) one random in uv1.x, and its
        // root-to-tip height in uv1.y (positions are already 0..1 tall).
        void tagBlades(types::MeshData &mesh, const uint32_t seed) {
            std::vector<uint32_t> parent(mesh.vertices.size());
            for (uint32_t i = 0; i < parent.size(); ++i) parent[i] = i;
            const auto find = [&](uint32_t x) {
                while (parent[x] != x) x = parent[x] = parent[parent[x]];
                return x;
            };
            for (std::size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
                const uint32_t a = find(mesh.indices[i]);
                parent[find(mesh.indices[i + 1])] = a;
                parent[find(mesh.indices[i + 2])] = a;
            }
            for (uint32_t i = 0; i < parent.size(); ++i)
                mesh.vertices[i].uv1 = {unit(hash(find(i) * 0x9e3779b9U ^ seed)),
                                        std::clamp(mesh.vertices[i].position.y, 0.0f, 1.0f)};
        }

        [[nodiscard]] uint64_t tileKey(const glm::ivec2 key) {
            return (static_cast<uint64_t>(static_cast<uint32_t>(key.x)) << 32) | static_cast<uint32_t>(key.y);
        }
    }

    Landscape::Landscape(World &world, const physics::Simulation *simulation) : world_{world}, simulation_{simulation} {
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

    bool Landscape::owns(const Instance &instance) const noexcept {
        return &instance == treePhysicsRoot_;
    }

    void Landscape::updateTreePhysics(const float dt) {
        if (!simulation_ || (forests_.empty() && treeBodies_.empty())) return;
        treePhysicsCountdown_ -= dt;
        if (treePhysicsCountdown_ > 0.0f) return;
        treePhysicsCountdown_ = 0.2f;

        constexpr float nearDistance = 22.0f;
        constexpr float farDistance = 30.0f;
        constexpr float reachableHeight = 3.2f;
        constexpr std::size_t maxNewBodies = 16;
        if (treePhysicsRoot_) {
            const auto children = treePhysicsRoot_->children();
            const std::unordered_set<Instance *> parts{children.begin(), children.end()};
            for (auto &[forest, bodies] : treeBodies_)
                std::erase_if(bodies.live, [&](const auto &entry) { return !parts.contains(entry.second); });
        }
        const auto removeBodies = [](TreeBodies &bodies) {
            for (const auto &[index, part] : bodies.live) part->destroy();
            bodies.live.clear();
        };
        for (auto it = treeBodies_.begin(); it != treeBodies_.end();) {
            if (std::ranges::find(forests_, it->first) == forests_.end()) {
                removeBodies(it->second);
                it = treeBodies_.erase(it);
            } else {
                ++it;
            }
        }

        // A combat rig contributes many colliders, but only one centre per
        // small patch of ground is needed to stream nearby trunks.
        const auto moving = simulation_->movingBodyPositions();
        std::map<uint64_t, glm::vec3> centres;
        for (const glm::vec3 p : moving) {
            const glm::ivec2 cell{glm::floor(glm::vec2{p.x, p.z} / 4.0f)};
            centres.try_emplace(tileKey(cell), p);
        }
        struct Candidate {
            float distance2;
            const ForestInstance::Tree *tree;
            const TreeCollisionModel *model;
            TreeBodies *bodies;
            std::size_t index;
        };
        std::vector<Candidate> candidates;
        for (const ForestInstance *forest : forests_) {
            const auto models = treeCollisionModels(forest->treeAsset());
            const TerrainInstance *terrain = terrainOf(*forest);
            auto existing = treeBodies_.find(forest);
            if (!terrain || models.empty()) {
                if (existing != treeBodies_.end()) {
                    removeBodies(existing->second);
                    treeBodies_.erase(existing);
                }
                continue;
            }
            auto &bodies = treeBodies_[forest];
            if (bodies.terrain != terrain || bodies.terrainVersion != terrain->version() ||
                bodies.forestVersion != forest->version()) {
                removeBodies(bodies);
                bodies.terrain = terrain;
                bodies.terrainVersion = terrain->version();
                bodies.forestVersion = forest->version();
            }
            const auto dist2 = [&](const glm::vec3 p) {
                float closest = farDistance * farDistance + 1.0f;
                for (const auto &[key, centre] : centres) {
                    if (centre.y < p.y - 3.0f || centre.y > p.y + 10.0f) continue;
                    const glm::vec2 delta{centre.x - p.x, centre.z - p.z};
                    closest = std::min(closest, glm::dot(delta, delta));
                }
                return closest;
            };
            const auto &trees = forest->trees();
            std::erase_if(bodies.live, [&](const auto &entry) {
                if (entry.first < trees.size() && dist2(trees[entry.first].position) <= farDistance * farDistance)
                    return false;
                entry.second->destroy();
                return true;
            });
            if (centres.empty()) continue;
            for (std::size_t index = 0; index < trees.size(); ++index) {
                const auto &tree = trees[index];
                const auto &model = models[tree.variant % models.size()];
                if (model.capsules.empty() || bodies.live.contains(index)) continue;
                const float distance = dist2(tree.position);
                if (distance <= nearDistance * nearDistance)
                    candidates.push_back({distance, &tree, &model, &bodies, index});
            }
        }
        const std::size_t count = std::min(maxNewBodies, candidates.size());
        std::ranges::partial_sort(candidates, candidates.begin() + count, {}, &Candidate::distance2);
        for (const Candidate &candidate : std::span{candidates}.first(count)) {
            const auto &tree = *candidate.tree;
            const auto &model = *candidate.model;
            std::vector<physics::Collider> colliders;
            for (const TreeCapsule &segment : model.capsules) {
                const float radius = segment.radius * tree.scale;
                const glm::vec3 a = (segment.a - model.centre) * tree.scale;
                const glm::vec3 b = (segment.b - model.centre) * tree.scale;
                if (radius < 0.035f || std::min(a.y, b.y) - radius > reachableHeight) continue;
                const glm::vec3 along = b - a;
                const float length = glm::length(along);
                if (length < 1.0e-3f) continue;
                colliders.push_back({.geometry = physics::Shapes::Capsule{radius, std::max(0.01f, length - 2.0f * radius)},
                                     .localPose = {(a + b) * 0.5f, glm::rotation(glm::vec3{0, 1, 0}, along / length)}});
            }
            if (colliders.empty()) continue;
            if (!treePhysicsRoot_) {
                auto root = std::make_unique<Instance>(std::vector<ClassAttribute>{}, InstanceType::Nothing, "Tree Physics");
                treePhysicsRoot_ = root.get();
                world_.addChild(std::move(root));
            }
            auto wood = std::make_unique<Part>(Part::Shape::Box, glm::vec3{1.0f}, "Wood");
            wood->setVisible(false);
            wood->setColliders(std::move(colliders));
            wood->setLocalPFrame({tree.position, glm::angleAxis(tree.yaw, glm::vec3{0, 1, 0})});
            Instance &part = treePhysicsRoot_->addChild(std::move(wood));
            candidate.bodies->live.emplace(candidate.index, &part);
        }
    }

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
        if (&instance == treePhysicsRoot_) {
            treePhysicsRoot_ = nullptr;
            treeBodies_.clear();
            return;
        }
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
        const auto collisionModels = treeCollisionModels(assetId);
        for (const auto &[variantName, parts] : byVariant) {
            TreeVariant variant;
            bool any = false;
            bool measured = false;
            glm::vec3 firstGround{0.0f};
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
                glm::vec3 anchor{(low.x + high.x) * 0.5f, low.y, (low.z + high.z) * 0.5f};
                if (!measured) {
                    firstGround = anchor;
                    if (model.variants.size() < collisionModels.size()) {
                        firstGround = collisionModels[model.variants.size()].centre;
                        firstGround.y = low.y;
                    }
                }
                if (!collisionModels.empty()) anchor = firstGround;
                const glm::mat4 ground = glm::translate(glm::mat4{1.0f}, -anchor);
                const glm::vec3 centre = anchor + glm::vec3{0.0f, variant.height * 0.5f, 0.0f};
                if (measured)
                    variant.boundsRadius = std::max(variant.boundsRadius, glm::length(glm::max(glm::abs(low - centre), glm::abs(high - centre))));
                for (const Part &part : parts)
                    if (part.lod == lod) {
                        const types::SceneObjectData &object = data->objects[part.object];
                        variant.lods[static_cast<std::size_t>(lod)].push_back(
                            {.mesh = data->meshes[object.meshIndex], .base = ground * object.worldTransform,
                             .rigidWood = !collisionModels.empty() && object.name.ends_with("_wood")});
                    }
                if (!measured) {
                    variant.height = std::max(high.y - low.y, 0.1f);
                    const glm::vec3 modelCentre = anchor + glm::vec3{0.0f, variant.height * 0.5f, 0.0f};
                    variant.boundsRadius = glm::length(glm::max(glm::abs(low - modelCentre), glm::abs(high - modelCentre)));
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
        bundle.samplers.push_back({.wrapS = types::TextureWrap::ClampToEdge, .wrapT = types::TextureWrap::ClampToEdge});
        bundle.textures.push_back({.imageIndex = 0, .samplerIndex = 0});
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
        // Many narrow blades rather than a few wide ones: a clump spans
        // about 0.6 m in a Density 14 meadow, so a width of 0.024 is a blade
        // about 1.5 cm across. Long blades get an extra strip for the arch.
        bundle.meshes.push_back(makeClump({.blades = 44, .radius = 0.26f, .width = 0.024f, .minHeight = 0.35f,
                                           .lean = 0.5f, .segments = 3}, 101U));
        bundle.meshes.push_back(makeClump({.blades = 20, .radius = 0.2f, .width = 0.03f, .minHeight = 0.45f,
                                           .lean = 0.62f, .segments = 4}, 202U));
        // Mid and far clumps: fewer, wider blades. Out there a 1.5 cm blade
        // is under a pixel and shimmers; a wider one holds steady.
        bundle.meshes.push_back(makeClump({.blades = 14, .radius = 0.32f, .width = 0.13f, .minHeight = 0.5f,
                                           .lean = 0.4f, .segments = 2}, 404U));
        bundle.meshes.push_back(makeClump({.blades = 20, .radius = 0.26f, .width = 0.065f, .minHeight = 0.4f,
                                           .lean = 0.45f, .segments = 2}, 505U));
        // The ground mat: short blades fanned out and lying nearly flat
        // (scaled a few centimetres tall but a hand's length across), so
        // between the standing blades there is more grass, not soil.
        bundle.meshes.push_back(makeClump({.blades = 36, .radius = 0.36f, .width = 0.05f, .minHeight = 0.4f,
                                           .lean = 0.45f, .segments = 2}, 606U));
        for (auto &mesh : bundle.meshes) mesh.generateLods = false;
        const render::SceneAssetHandles handles = upload_(bundle);
        if (handles.meshes.size() < 5)
            return;
        grassMeshes_[Fine] = handles.meshes[0];
        grassMeshes_[Tall] = handles.meshes[1];
        grassMeshes_[Far] = handles.meshes[2];
        grassMid_ = handles.meshes[3];
        grassMeshes_[Mat] = handles.meshes[4];

        const auto loadPlant = [&](const unsigned char *bytes, const std::size_t size, const std::string_view name,
                                   const std::initializer_list<GrassKind> kinds) {
            auto plant = assets::GltfImporter{}.loadGlb(std::as_bytes(std::span{bytes, size}), name);
            for (auto &mesh : plant.meshes) {
                mesh.generateLods = false;
                float ground = mesh.vertices.front().position.y;
                float top = ground;
                for (const auto &vertex : mesh.vertices) {
                    ground = std::min(ground, vertex.position.y);
                    top = std::max(top, vertex.position.y);
                }
                const float inverseHeight = 1.0f / std::max(0.01f, top - ground);
                const float widthScale = std::min(inverseHeight, 5.0f);
                for (auto &vertex : mesh.vertices) {
                    vertex.position.x *= widthScale;
                    vertex.position.z *= widthScale;
                    vertex.position.y = (vertex.position.y - ground) * inverseHeight;
                }
                tagBlades(mesh, static_cast<uint32_t>(size));
            }
            const auto uploaded = upload_(plant);
            std::size_t index = 0;
            for (const GrassKind kind : kinds)
                if (index < uploaded.meshes.size()) grassMeshes_[kind] = uploaded.meshes[index++];
        };
        using namespace vegetation;
        loadPlant(kMeadowGrass, kMeadowGrassSize, "Meadow grass", {Short});
        loadPlant(kBermudaGrass, kBermudaGrassSize, "Bermuda grass", {Dry, ShortAlt});
        loadPlant(kCelandine, kCelandineSize, "Celandine", {Flower, FlowerAlt});
    }

    // One tile of a world-anchored jittered grid: clumps never move as the
    // camera does, so tiles can be cached. Patches of short fine grass,
    // taller tussocks, tint and wildflowers come from low-frequency noise.
    void Landscape::stainTile(GrassTile &tile, const glm::ivec2 key, const GrassInstance &grass) {
        const auto &stains = grass.stains();
        if (tile.stainEpoch == grass.stainEpoch() && tile.stainSerial == grass.stainSerial())
            return;
        bool nearChanged = false, farChanged = false;
        // List ranks never change after building. The low four bits select
        // a near list, or kStainFar the far list.
        const auto paint = [&](uint32_t id, uint32_t total) {
            const uint32_t kind = id & 15U;
            auto &clump = (kind == kStainFar ? tile.far : tile.near[kind])[id >> 4U];
            const uint32_t tint = (clump.tint & 0xFFU) | (std::min(255U, total) << 8U);
            if (clump.tint != tint) {
                clump.tint = tint;
                (kind == kStainFar ? farChanged : nearChanged) = true;
            }
        };
        // A clear or FIFO eviction removes a prefix of the serials. A
        // newly built list needs the full history, including stains that
        // already reached the other lists of this tile.
        const bool rebuild = tile.stainEpoch == ~0U;
        auto expired = tile.deposits.begin();
        while (expired != tile.deposits.end() &&
               (rebuild || stains.empty() || expired->serial < stains.front().serial)) {
            auto it = tile.totals.find(expired->clump);
            it->second -= expired->amount;
            paint(expired->clump, it->second);
            if (it->second == 0) tile.totals.erase(it);
            ++expired;
        }
        tile.deposits.erase(tile.deposits.begin(), expired);
        const glm::vec2 low = glm::vec2{key} * kGrassTile;
        const glm::vec2 high = low + kGrassTile;
        const auto first = rebuild ? stains.begin()
            : std::ranges::upper_bound(stains, tile.stainSerial, {}, &GrassInstance::Stain::serial);
        for (auto it = first; it != stains.end(); ++it) {
            const auto &s = *it;
            const glm::vec2 centre{s.position.x, s.position.z};
            if (glm::distance(glm::clamp(centre, low, high), centre) >= s.radius)
                continue;
            for (uint32_t kind = 0; kind <= Far; ++kind) {
                const uint32_t slot = kind == Far ? kStainFar : kind;
                const auto &list = kind == Far ? tile.far : tile.near[kind];
                for (uint32_t i = 0; i < list.size(); ++i) {
                    const auto &p = list[i].positionYaw;
                    if (std::abs(p.x - centre.x) >= s.radius || std::abs(p.z - centre.y) >= s.radius ||
                        std::abs(p.y - s.position.y) > 0.6f) continue;
                    const float distance = glm::distance(glm::vec2{p.x, p.z}, centre);
                    if (distance >= s.radius) continue;
                    const float edge = 1.0f - distance / s.radius;
                    const auto add = static_cast<uint32_t>(std::lround(255.0f * s.amount * edge * (0.5f + 0.5f * edge)));
                    if (add == 0) continue;
                    const uint32_t id = i * 16 + slot;
                    tile.deposits.push_back({s.serial, id, add});
                    paint(id, tile.totals[id] += add);
                }
            }
        }
        tile.stainSerial = grass.stainSerial();
        tile.stainEpoch = grass.stainEpoch();
        if (nearChanged) tile.nearKey = ++nextGrassKey_;
        if (farChanged) tile.farKey = ++nextGrassKey_;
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
                render::GrassClump blade = clump;
                // Tall blades in patches (tussocks) and a few strays standing
                // over the sward anywhere.
                const bool stray = !tussock && unit(hash(h + 25U)) < 0.06f;
                if (stray)
                    blade.height *= 1.7f + 1.1f * unit(hash(h + 26U));
                GrassKind kind = tussock || stray ? Tall : Fine;
                const float detail = unit(hash(h + 20U));
                if (!tussock && !stray && detail < 0.3f) {
                    kind = detail < 0.06f && lush < 0.55f ? Dry : detail < 0.13f ? ShortAlt : Short;
                    blade.height *= kind == Dry ? 0.23f : 0.48f;
                    blade.positionYaw.y = y - 0.004f;
                    blade.spread = std::max(cell, blade.height);
                    if (kind == Dry) blade.tint = 3;
                }
                tile.near[kind].push_back(blade);
                high = std::max(high, y + blade.height);
                // The ground mat under every clump, a little darker (in the
                // shade of the blades over it).
                tile.near[Mat].push_back({.positionYaw = {p.x, y - 0.01f, p.y, unit(hash(h + 21U)) * glm::two_pi<float>()},
                                          .spread = cell * 2.8f * (0.85f + 0.3f * unit(hash(h + 22U))),
                                          .height = std::min(0.12f, grass.bladeHeight() * (0.18f + 0.14f * unit(hash(h + 23U)))),
                                          .rank = unit(hash(h + 24U)),
                                          .tint = tint == 0U ? 0U : tint - 1U});
                // Wildflowers in drifts.
                if (grass.flowers() <= 0.0f) continue;
                const float drift = valueNoise(p.x / 7.0f, p.y / 7.0f, seed + 15U);
                // Give flowers a sparse baseline and denser drifts. Their
                // budget is independent of grass density above two clumps/m².
                const float chance = grass.flowers() * (0.15f + 0.85f * smooth(0.42f, 0.8f, drift)) *
                                     std::min(1.0f, 2.0f / density);
                if (unit(hash(h + 6U)) < chance) {
                    const float flowerHeight = std::min(0.5f, grass.bladeHeight() * (1.3f + 0.8f * unit(hash(h + 7U))));
                    const GrassKind flower = unit(hash(h + 16U)) < 0.5f ? Flower : FlowerAlt;
                    tile.near[flower].push_back({.positionYaw = {p.x, y - 0.008f, p.y, yaw},
                                                .spread = flowerHeight, .height = flowerHeight,
                                                .rank = unit(hash(h + 11U)), .tint = 7U});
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
        // The projection's vertical focal scale (cot of half the field of
        // view): row 1 of P*V is p11 times a unit row of the view rotation.
        const float focal = std::max(glm::length(glm::vec3{viewProjection[0][1], viewProjection[1][1], viewProjection[2][1]}),
                                     1.0e-3f);
        // A Forest's authored LOD distances hold for its average tree at a
        // 70 degree field of view.
        constexpr float kReferenceFocal = 1.4281480f; // 1 / tan(35 deg)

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
            bool canopyWind{false};
            bool shadowOnly{false};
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
            // Earlier mesh LOD transitions on scaled presets keep the
            // expensive middle bands from growing with the number of trees
            // (the LOD1/LOD2 meshes are tens of thousands of triangles: at
            // 0.7 instead of 0.23 the trees cost 21M triangles and 15 ms at
            // 1440p). Apparent size below still keeps a tree that fills the
            // view detailed.
            const float bandScale = foliageLodScale_ * glm::mix(0.65f, 1.0f, foliageLodScale_);
            const float outer = forest->lod2Distance() * bandScale;
            const float width = std::max(0.0f, forest->billboardDistance() - forest->lod2Distance());
            const float limits[3] = {forest->lod1Distance() * bandScale, outer,
                                     outer + width * bandScale * bandScale};
            // The far field (thousands of LOD2 trees and billboards) is most of
            // the tree cost once the bands are pulled in, so the foliage scale
            // shortens the draw distance too -- but by its square root, and
            // never below half, so the horizon thins rather than ends.
            const float drawScale = std::max(std::sqrt(foliageLodScale_), 0.5f);
            const float drawDistance = forest->drawDistance() * drawScale;
            const float draw2 = drawDistance * drawDistance;
            const TerrainInstance *forestTerrain = terrainOf(*forest);
            float meanRadius = 0.0f;
            for (const TreeVariant &variant : model->variants)
                meanRadius += variant.boundsRadius;
            meanRadius *= 0.5f * (forest->minScale() + forest->maxScale()) / static_cast<float>(variants);
            const std::vector<ForestInstance::Tree> &trees =
                forestTerrain != nullptr && settling(forestTerrain) ? forest->placedTrees() : forest->trees();
            for (const ForestInstance::Tree &tree : trees) {
                const glm::vec3 offset = tree.position - camera;
                const float distance2 = glm::dot(offset, offset);
                if (distance2 > draw2)
                    continue;
                const TreeVariant &variant = model->variants[tree.variant % variants];
                const float height = variant.height * tree.scale;
                if (!frustum.sees(tree.position + glm::vec3{0.0f, height * 0.5f, 0.0f}, variant.boundsRadius * tree.scale))
                    continue;
                // LOD by how big the tree looks, not by distance alone: the
                // distance as it would be for the forest's average tree at
                // the reference field of view. A big tree, or a zoomed-in
                // view, keeps its detail further out; a sapling drops sooner.
                const float apparent = variant.boundsRadius * tree.scale / std::max(meanRadius, 1.0e-3f) *
                                       (focal / kReferenceFocal);
                const float distance = std::sqrt(distance2) / std::max(apparent, 1.0e-3f);
                int band = 0;
                // Preserve the authored high-detail canopy at inspection distance,
                // even when the quality setting pulls the outer bands inward.
                const float closeDistance = std::min(forest->lod1Distance(), std::clamp(height * 0.8f, 3.0f, 10.0f));
                const float elevation = std::clamp(-offset.y, 0.0f, height) + offset.y;
                const float close2 = offset.x * offset.x + offset.z * offset.z + elevation * elevation;
                if (close2 >= closeDistance * closeDistance)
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
                    const auto &variantLods = model->variants[v].lods;
                    const bool proxyShadow = lod < 2 && foliageLodScale_ < 0.999f && !variantLods[2].empty();
                    const uint32_t shadowCascades = foliageLodScale_ >= 0.999f ? 0xFu : lod == 0 ? 0x3u : 0xEu;
                    for (const TreePart &part : variantLods[static_cast<std::size_t>(lod)]) {
                        const std::size_t index = bucket();
                        std::vector<glm::mat4> &transforms = buckets_[index];
                        transforms.reserve(list.size());
                        for (const glm::mat4 &root : list)
                            transforms.push_back(root * part.base);
                        // Wood and billboards stay still. The renderer applies
                        // wind only to foliage primitives, even in mixed meshes.
                        pending.push_back({.bucket = index, .mesh = part.mesh,
                                           .windSway = lod < 3 && !part.rigidWood ? forest->windSway() * 0.35f : 0.0f,
                                           .plantHeight = plantHeight,
                                           .flutter = lod < 2 && !part.rigidWood ? forest->leafFlutter() : 0.0f,
                                           .swayFrequency = 2.2f / std::sqrt(std::max(plantHeight, 1.0f)),
                                           .castsShadows = lod < 2 && !proxyShadow,
                                           .shadowCascades = shadowCascades,
                                           // Far trees take the lean foliage shader once the
                                           // foliage scale is turned down (stock look otherwise).
                                           .grassShader = lod >= 1 && foliageLodScale_ < 0.999f,
                                           .canopyWind = true});
                    }
                    // Keep the close canopy in the color pass. Its authored
                    // LOD2 silhouette is enough for the filtered shadow map.
                    if (proxyShadow)
                        for (const TreePart &part : variantLods[2]) {
                            const std::size_t index = bucket();
                            auto &transforms = buckets_[index];
                            transforms.reserve(list.size());
                            for (const glm::mat4 &root : list)
                                transforms.push_back(root * part.base);
                            pending.push_back({.bucket = index, .mesh = part.mesh, .windSway = 0.0f,
                                               .plantHeight = plantHeight, .castsShadows = true,
                                               .shadowCascades = shadowCascades, .shadowOnly = true});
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
        float spent = 0.0f;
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
            // Not scaled by the foliage quality: thinned near grass is bare
            // ground at once (the scale shortens the trees' bands instead).
            const float fullRadius2 = kGrassLodBudget / density;
            const float farScale = density / std::max(std::min(density * 0.25f, kFarGrassDensity), 1.0e-3f);
            const auto keepAt = [&](const float scale, const float distance2) {
                return std::clamp(scale * fullRadius2 / std::max(distance2, 1.0e-4f), kGrassMinKeep, 1.0f);
            };
            // Clumps of a rank-sorted list that a kept fraction draws.
            const auto prefix = [](const std::vector<render::GrassClump> &list, const float keep) {
                const auto end = std::ranges::partition_point(list, [&](const render::GrassClump &c) { return c.rank < keep; });
                return static_cast<uint32_t>(end - list.begin());
            };

            enum Run : std::size_t {
                FineNear, TallNear, ShortNear, ShortAltNear, DryNear, FlowerNear, FlowerAltNear, MatNear,
                FineMid, TallMid, FarRun, kRuns
            };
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
            struct TileVisit {
                float distance2;
                glm::ivec2 key;
                bool near;
            };
            const auto radius2 = [](const float r) { return r * r; };
            const float outer2 = radius2(radius + tileHalfDiagonal);
            const float near2 = radius2(nearRadius + tileHalfDiagonal);
            std::vector<TileVisit> visibleTiles;
            for (int tz = centre.y - reach; tz <= centre.y + reach; ++tz)
                for (int tx = centre.x - reach; tx <= centre.x + reach; ++tx) {
                    const glm::vec2 delta = (glm::vec2{tx, tz} + 0.5f) * kGrassTile - eye;
                    const float distance2 = glm::dot(delta, delta);
                    if (distance2 > outer2)
                        continue;
                    visibleTiles.push_back({distance2, {tx, tz}, distance2 < near2});
                }
            // Keep each mesh/material run intact while feeding nearby opaque
            // tiles first, so early depth can reject covered blade fragments.
            std::ranges::sort(visibleTiles, {}, &TileVisit::distance2);
            for (const TileVisit &build : visibleTiles) {
                if (terrainSettling || spent >= kGrassBuildBudget) break;
                const auto tile = state.tiles.find(tileKey(build.key));
                if (tile != state.tiles.end() && (build.near ? tile->second.nearBuilt : tile->second.farBuilt))
                    continue;
                const float cost = (build.near ? density : std::min(density * 0.25f, kFarGrassDensity)) *
                                   kGrassTile * kGrassTile;
                if (spent > 0.0f && spent + cost > kGrassBuildBudget)
                    break;
                spent += cost;
                buildGrassTile(*grass, *terrain, build.key, state.tiles[tileKey(build.key)], build.near);
            }
            for (const TileVisit &visit : visibleTiles) {
                const auto found = state.tiles.find(tileKey(visit.key));
                if (found == state.tiles.end()) continue;
                const glm::vec2 middle = (glm::vec2{visit.key} + 0.5f) * kGrassTile;
                GrassTile &tile = found->second;
                // Near and built, or else its far list stands in (if any).
                const bool near = visit.near && tile.nearBuilt;
                if (!near && !tile.farBuilt)
                    continue;
                if (tile.low > tile.high)
                    continue;
                const glm::vec3 sphere{middle.x, (tile.low + tile.high) * 0.5f, middle.y};
                const float sphereRadius = tileHalfDiagonal + (tile.high - tile.low) * 0.5f + 1.0f;
                if (!frustum.sees(sphere, sphereRadius))
                    continue;
                stainTile(tile, visit.key, *grass);
                // The tile's nearest point decides how much of it can be
                // kept; clumps further in are thinned per clump on the GPU.
                const glm::vec2 lowCorner = glm::vec2{visit.key} * kGrassTile;
                const glm::vec2 closest = glm::clamp(eye, lowCorner, lowCorner + kGrassTile) - eye;
                const float rise = std::clamp(camera.y, tile.low, tile.high) - camera.y;
                const float nearest2 = glm::dot(closest, closest) + rise * rise;
                // Wind sway and LOD widening reach past the tile's clumps.
                const glm::vec4 bounds{sphere, sphereRadius + 2.0f};
                // Keys per list: a tile's lists share its build, not a key.
                const auto keyOf = [](const uint64_t built, const uint32_t kind) { return built * kGrassKinds + kind; };
                if (near) {
                    const float keep = keepAt(1.0f, nearest2);
                    const bool mid = nearest2 >= kGrassMidDistance * kGrassMidDistance;
                    const bool shade = nearest2 < kGrassShadowDistance * kGrassShadowDistance;
                    for (const GrassKind kind : {Fine, Tall}) {
                        const auto &list = tile.near[kind];
                        if (const uint32_t count = prefix(list, keep); count > 0)
                            runs[static_cast<std::size_t>(mid ? FineMid : FineNear) + kind].push_back(
                                {&list, keyOf(tile.nearKey, kind), count, bounds, shade});
                    }
                    if (const uint32_t count = prefix(tile.near[Mat], keep); count > 0 && grassMeshes_[Mat] && nearest2 < kGrassMatDistance * kGrassMatDistance)
                        runs[MatNear].push_back({&tile.near[Mat], keyOf(tile.nearKey, Mat), count, bounds, false});
                    if (nearest2 < kGrassShortDistance * kGrassShortDistance) {
                        for (const GrassKind kind : {Short, ShortAlt, Dry, Flower, FlowerAlt}) {
                            const auto &list = tile.near[kind];
                            if (!grassMeshes_[kind]) continue;
                            if (const uint32_t count = prefix(list, keep); count > 0)
                                runs[static_cast<std::size_t>(kind)].push_back(
                                    {&list, keyOf(tile.nearKey, kind), count, bounds, false});
                        }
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
                    glm::vec4{1.0f}, glm::vec4{1.0f}, glm::vec4{1.0f}, glm::vec4{1.0f},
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
                    batch.opaqueClumps = true;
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
            for (const GrassKind kind : {Short, ShortAlt, Dry, Flower, FlowerAlt}) {
                if (grassMeshes_[kind]) {
                    const float swayScale = kind == Dry ? 0.0f : 0.45f;
                    emit(static_cast<Run>(kind), *grassMeshes_[kind], height, sway * swayScale,
                         nearLod + glm::vec4{0.0f, 0.0f, 0.0f, 1.0f});
                }
            }
            if (grassMeshes_[Mat])
                emit(MatNear, *grassMeshes_[Mat], std::min(0.12f, height * 0.3f), sway * 0.2f, nearLod);
            emit(FarRun, *grassMeshes_[Far], height, 0.0f, farLod);
        }
        // Feed actual dynamic collider poses into the resident vegetation.
        // Sleeping bodies still press against the blades underneath them.
        struct GrassContact {
            glm::vec4 positionReach;
            glm::vec4 parameters;
            float distance2;
        };
        std::vector<GrassContact> contacts;
        const auto addContact = [&](const glm::vec4 positionReach, const glm::vec4 parameters) {
            const glm::vec3 offset = glm::vec3{positionReach} - camera;
            contacts.push_back({positionReach, parameters, glm::dot(offset, offset)});
        };
        for (const auto &touch : touches)
            addContact({touch.position, touch.radius}, {touch.pressure, touch.blood ? 1.0f : 0.0f, 0.0f, 0.0f});
        if (simulation_ && !grassBatches.empty()) {
            constexpr glm::vec3 reach{16.0f, 12.0f, 16.0f};
            const auto probe = simulation_->probeRegion(camera - reach, camera + reach, {}, true);
            for (const auto &entry : probe.entries()) {
                const PFrame pose = compose(entry.pose, entry.collider.localPose);
                glm::vec3 middle = pose.position;
                glm::vec3 axis{0.0f};
                float radius;
                if (const auto *capsule = std::get_if<physics::Shapes::Capsule>(&entry.collider.geometry)) {
                    axis = pose.rotation * glm::vec3{0.0f, capsule->height * 0.5f, 0.0f};
                    radius = capsule->radius;
                } else if (const auto *sphere = std::get_if<physics::Shapes::Sphere>(&entry.collider.geometry)) {
                    radius = sphere->radius;
                } else {
                    middle = (entry.minimum + entry.maximum) * 0.5f;
                    const glm::vec3 half = (entry.maximum - entry.minimum) * 0.5f;
                    radius = std::min({half.x, half.y, half.z});
                    const int longest = half.x >= half.y && half.x >= half.z ? 0 : half.y >= half.z ? 1 : 2;
                    axis[longest] = half[longest] - radius;
                }
                if (radius < 0.025f) continue;
                const bool reachesGrass = std::ranges::any_of(grasses_, [&](GrassInstance *grass) {
                    const TerrainInstance *terrain = terrainOf(*grass);
                    if (!terrain || std::abs(middle.x) > terrain->size() * 0.5f ||
                        std::abs(middle.z) > terrain->size() * 0.5f)
                        return false;
                    return entry.minimum.y <= terrain->heightAt(middle.x, middle.z) + 3.0f * grass->bladeHeight();
                });
                if (reachesGrass)
                    addContact({middle, glm::length(axis) + radius + 0.1f}, {axis, radius});
            }
        }
        grassFrame_.touchCount = static_cast<uint32_t>(std::min(contacts.size(), render::GrassFrameData::kMaxTouches));
        std::partial_sort(contacts.begin(), contacts.begin() + grassFrame_.touchCount, contacts.end(),
                          [](const GrassContact &a, const GrassContact &b) { return a.distance2 < b.distance2; });
        for (uint32_t i = 0; i < grassFrame_.touchCount; ++i) {
            grassFrame_.touch[i] = contacts[i].positionReach;
            grassFrame_.touchInfo[i] = contacts[i].parameters;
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
                .canopyWind = entry.canopyWind,
                .shadowOnly = entry.shadowOnly,
            });
        batches.insert(batches.end(), grassBatches.begin(), grassBatches.end());
    }
}
