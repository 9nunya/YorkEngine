#ifndef YORK_ENGINE_LANDSCAPE_HXX
#define YORK_ENGINE_LANDSCAPE_HXX

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <glm/glm.hpp>

#include "engine/core/event.hxx"
#include "engine/render/terrain_surface.hxx"
#include "render/render_frame.hxx"
#include "render/visual_assets.hxx"
#include "types/scene_data.hxx"

namespace york::engine {
    class ForestInstance;
    class GrassInstance;
    class Instance;
    class TerrainInstance;
    class World;
    namespace physics { class Simulation; }

    // Turns the World's Terrain, Forest and Grass into render work each
    // frame: culled terrain chunks, and instanced trees (by LOD) and grass
    // (cached in world tiles around the camera). GPU resources are made
    // lazily, once the Engine can upload.
    class Landscape {
    public:
        struct ModelData {
            std::vector<render::MeshId> meshes;
            std::vector<types::SceneObjectData> objects;
            // Per mesh, bind-pose extents in the mesh's own units.
            std::vector<std::pair<glm::vec3, glm::vec3>> bounds;
        };
        using Uploader = std::function<render::SceneAssetHandles(const types::VisualAssetBundle &)>;
        // Frees one upload (deferred until no frame in flight uses it).
        using Releaser = std::function<void(render::SceneAssetHandles)>;
        using ModelSource = std::function<std::optional<ModelData>(std::string_view assetId)>;

        // Grass tiles are this many metres square.
        static constexpr float kGrassTile = 8.0f;
        // Grass never draws beyond these (whatever its Radius / Density say),
        // keeping its cost bounded.
        static constexpr float kMaxNearGrassRadius = 30.0f;
        static constexpr float kFarGrassDensity = 20.0f;

        explicit Landscape(World &world, const physics::Simulation *simulation = nullptr);
        ~Landscape();
        Landscape(const Landscape &) = delete;
        Landscape &operator=(const Landscape &) = delete;

        void setGpu(Uploader upload, Releaser release, ModelSource models);
        // Drops cached tree models (another project's assets).
        void forgetModels();
        void updateTreePhysics(float dt);
        [[nodiscard]] bool owns(const Instance &instance) const noexcept;

        // Appends this frame's terrain chunks and vegetation batches. The
        // batches point into storage owned here, valid until the next call.
        void build(const glm::mat4 &viewProjection, glm::vec3 camera,
                   std::vector<render::RenderItem> &items, std::vector<render::InstanceBatch> &batches);

        // Global multiplier on every Forest's LOD and billboard distances
        // (1.0 = each Forest's authored distances). Below 1 it pulls the LOD
        // bands in, so trees drop to coarser meshes and billboards closer to
        // the camera -- the main lever on the geometry-bound tree cost. A
        // perf/quality knob, not authored content. YORK_FOLIAGE_SCALE overrides.
        void setFoliageLodScale(float scale);
        [[nodiscard]] float foliageLodScale() const noexcept { return foliageLodScale_; }

        // Global multiplier on terrain mesh density (1.0 = the authored
        // Resolution). Below 1 the terrain is rebuilt on a coarser grid
        // (triangle count falls with the square of the scale), trading fine
        // ground relief for a large cut in the geometry-bound terrain cost.
        // Must be set before the terrain first builds. YORK_TERRAIN_DETAIL
        // overrides it. A perf/quality knob, not authored content.
        void setTerrainDetailScale(float scale);
        [[nodiscard]] float terrainDetailScale() const noexcept { return terrainDetailScale_; }

    private:
        struct Chunk {
            render::MeshId mesh;
            glm::vec3 centre;
            float radius;
        };
        struct TerrainGpu {
            uint64_t version{};
            uint64_t surfaceVersion{};
            uint64_t builtFrame{};
            std::vector<Chunk> chunks;
            render::SceneAssetHandles handles;
            // The layered ground (TerrainSurface), the chunks' material.
            // Rebuilt only when the layer materials change: a procedural
            // stand-in at once, the photographic one from a worker after.
            TerrainSurface::LayerNames layers;
            render::SceneAssetHandles surface;
            std::optional<render::MaterialId> material;
            std::optional<std::future<TerrainSurface::Built>> pending;
            TerrainSurface::LayerNames pendingLayers;
        };
        struct TreePart {
            render::MeshId mesh;
            glm::mat4 base{1.0f};
            bool rigidWood{false};
        };
        struct TreeVariant {
            // By LOD number as named in the file; a missing LOD is empty.
            std::array<std::vector<TreePart>, 4> lods;
            float height{1.0f};
            float boundsRadius{1.0f};
        };
        struct TreeModel {
            std::vector<TreeVariant> variants;
        };
        struct TreeModelEntry {
            std::optional<TreeModel> model;
            // A model that failed to load is tried again from this frame.
            uint64_t retryFrame{};
        };

        // Near blade, ground cover and flower meshes, plus the far clump.
        // Mat is the carpet of short blades lying almost flat under
        // everything else, so the soil never shows between clumps.
        enum GrassKind : uint32_t { Fine, Tall, Short, ShortAlt, Dry, Flower, FlowerAlt, Mat, Far, kGrassKinds };
        // Stain ids: clump index * 16 + list, list kStainFar naming the far list.
        static constexpr uint32_t kStainFar = 15U;
        static_assert(Far < kStainFar);
        // Distance LOD. Every clump is kept within sqrt(budget / density)
        // metres (13 m at Density 14, 6 m at 80); past that the density falls
        // with the square of the distance (the survivors widening to keep
        // the cover), so the clumps on screen -- and the cost -- stay about
        // the same whatever the Density and Radius. The quality scale does
        // not touch this: thin near grass reads as bare ground at once.
        static constexpr float kGrassLodBudget = 2500.0f;
        static constexpr float kGrassMinKeep = 0.04f;
        // Near tiles this far out draw the cheaper mid-detail clump.
        static constexpr float kGrassMidDistance = 8.0f;
        // Short kinds and flowers draw out to here.
        static constexpr float kGrassShortDistance = 14.0f;
        // The ground mat draws to here: past it the ground is seen too
        // obliquely to show between the standing clumps.
        static constexpr float kGrassMatDistance = 10.0f;
        // Only grass this close shades (into the nearest cascade).
        static constexpr float kGrassShadowDistance = 10.0f;
        // Budget cold-tile construction across all grass in a frame.
        static constexpr float kGrassBuildBudget = 8000.0f;
        struct GrassTile {
            // Near lists sorted by rank so a distance-LOD draw is a prefix.
            std::array<std::vector<render::GrassClump>, Far> near;
            std::vector<render::GrassClump> far;
            // Residency keys of the lists (fresh whenever they are rebuilt):
            // the renderer uploads each list once and keeps it on the GPU.
            uint64_t nearKey{};
            uint64_t farKey{};
            bool nearBuilt{false};
            bool farBuilt{false};
            // Keep unsaturated sums for just the stained clumps. Eviction
            // subtracts the original contributions even after tint hit 255.
            struct Deposit {
                uint32_t serial, clump, amount;
            };
            std::vector<Deposit> deposits;
            std::unordered_map<uint32_t, uint32_t> totals;
            uint32_t stainSerial{};
            uint32_t stainEpoch{~0U};
            // Height range of what it holds; empty while low > high.
            float low{1.0e9f};
            float high{-1.0e9f};
        };
        struct GrassState {
            uint64_t grassVersion{};
            uint64_t terrainVersion{};
            const TerrainInstance *terrain{};
            std::unordered_map<uint64_t, GrassTile> tiles;
        };

        void track(Instance &instance);
        void untrack(Instance &instance);
        void buildTerrain(const TerrainInstance &terrain, TerrainGpu &gpu);
        void releaseTerrain(TerrainGpu &gpu);
        // Keeps the ground's layered material current (see TerrainGpu).
        void ensureSurface(const TerrainInstance &terrain, TerrainGpu &gpu);
        // Keeps the ground material in step with the Terrain's layers.
        void updateSurface(const TerrainInstance &terrain, TerrainGpu &gpu);
        void releaseSurface(TerrainGpu &gpu);
        const TreeModel *treeModel(const std::string &assetId);
        void ensureGrassMeshes();
        // Bakes the grass's stains the tile has not had yet into its clumps,
        // and gives a changed list a fresh residency key so it is re-uploaded.
        void stainTile(GrassTile &tile, glm::ivec2 key, const GrassInstance &grass);
        void buildGrassTile(const GrassInstance &grass, const TerrainInstance &terrain, glm::ivec2 key,
                            GrassTile &tile, bool near);

        World &world_;
        Event<Instance *, Instance *>::Connection added_;
        Event<Instance *, Instance *>::Connection removing_;
        std::vector<TerrainInstance *> terrains_;
        std::vector<ForestInstance *> forests_;
        std::vector<GrassInstance *> grasses_;
        const physics::Simulation *simulation_;
        Instance *treePhysicsRoot_{};
        float treePhysicsCountdown_{};
        struct TreeBodies {
            const TerrainInstance *terrain{};
            uint64_t forestVersion{};
            uint64_t terrainVersion{};
            std::unordered_map<std::size_t, Instance *> live;
        };
        std::unordered_map<const ForestInstance *, TreeBodies> treeBodies_;
        float foliageLodScale_{1.0f};
        float terrainDetailScale_{1.0f};
        Uploader upload_;
        Releaser release_;
        ModelSource models_;
        // Where photographic ground layers are read from (found on first use).
        std::optional<std::filesystem::path> assetRoot_;
        uint64_t frame_{};
        uint64_t grassRetryFrame_{};
        std::unordered_map<const TerrainInstance *, TerrainGpu> terrainGpu_;
        std::map<std::string, TreeModelEntry, std::less<>> treeModels_;
        std::unordered_map<const GrassInstance *, GrassState> grassState_;
        // Per GrassKind mesh.
        std::array<std::optional<render::MeshId>, kGrassKinds> grassMeshes_;

        // Fewer, wider blades: near tiles past kGrassMidDistance, and every
        // grass shadow.
        std::optional<render::MeshId> grassMid_;
        // This frame's grass tints and trampling, named by every grass batch.
        render::GrassFrameData grassFrame_;
        uint64_t nextGrassKey_{};
        // Per-frame transform storage the batches point into.
        std::vector<std::vector<glm::mat4>> buckets_;
    };
}

#endif // YORK_ENGINE_LANDSCAPE_HXX
