#ifndef YORK_ENGINE_LANDSCAPE_INSTANCES_HXX
#define YORK_ENGINE_LANDSCAPE_INSTANCES_HXX

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <glm/glm.hpp>

#include "engine/core/instance.hxx"
#include "engine/physics/height_field.hxx"

namespace york::engine {
    // Procedural hills: a square heightfield centred on the World origin,
    // rendered in culled chunks with a generated grass/dirt/rock surface.
    // Height queries (GetHeight/GetNormal) work without a GPU. Forest and
    // Grass children dress it. Dynamic bodies collide with it (the
    // simulation treats it as a physics::HeightFieldSource).
    class TerrainInstance final : public Instance, public physics::HeightFieldSource {
    public:
        explicit TerrainInstance(std::string name = "Terrain");

        // Metres across (square, centred on the origin).
        [[nodiscard]] float size() const noexcept { return size_; }
        void setSize(float metres);
        // Height samples per side (65-2049).
        [[nodiscard]] int resolution() const noexcept { return resolution_; }
        void setResolution(int samples);
        // Metres from the lowest valley to the highest hill top.
        [[nodiscard]] float height() const noexcept { return height_; }
        void setHeight(float metres);
        // Metres: the width of a typical hill.
        [[nodiscard]] float hillScale() const noexcept { return hillScale_; }
        void setHillScale(float metres);
        [[nodiscard]] int seed() const noexcept { return seed_; }
        void setSeed(int seed);
        // Metres around the origin that are kept nearly flat (a spawn area).
        [[nodiscard]] float flatRadius() const noexcept { return flatRadius_; }
        void setFlatRadius(float metres);
        // 0..1: jagged mountain ground. Sharp ridges, crags and stepped rock
        // bands (ledges between cliff faces) on the high ground, while the
        // valleys stay rolling. 0 is the plain hills.
        [[nodiscard]] float ruggedness() const noexcept { return ruggedness_; }
        void setRuggedness(float amount);

        // ---- surface: what the ground looks like (no effect on its shape) ---
        // The material each layer role uses (TerrainSurface roles: Grass,
        // DryGrass, Dirt, Damp, Scree, Rock, Cliff, Peak), by
        // assets/materials name. A name not on disk gets a procedural
        // stand-in of the same role.
        [[nodiscard]] const std::string &layerMaterial(std::uint32_t role) const;
        void setLayerMaterial(std::uint32_t role, std::string name);
        [[nodiscard]] const std::array<std::string, 8> &layerMaterials() const noexcept { return layers_; }
        // Degrees of slope where bare rock takes over (scree just below it),
        // and where it turns to cliff.
        [[nodiscard]] float rockAngle() const noexcept { return rockAngle_; }
        void setRockAngle(float degrees);
        [[nodiscard]] float cliffAngle() const noexcept { return cliffAngle_; }
        void setCliffAngle(float degrees);
        // 0..1 of Height above which the Peak layer (snow by default) caps
        // the ground; 1 = none.
        [[nodiscard]] float peakLine() const noexcept { return peakLine_; }
        void setPeakLine(float fraction);
        // Bumped on every surface change: the look is rebuilt, the shape and
        // what stands on it are not.
        [[nodiscard]] uint64_t surfaceVersion() const noexcept { return surfaceVersion_; }

        // World height of the ground at (x, z); outside the terrain, its edge.
        [[nodiscard]] float heightAt(float x, float z) const;
        [[nodiscard]] glm::vec3 normalAt(float x, float z) const;
        // Bumped on every change: systems rebuild meshes and placement.
        [[nodiscard]] uint64_t version() const noexcept { return version_; }
        // The heightfield, row-major (z rows, x columns), resolution^2.
        [[nodiscard]] const std::vector<float> &heights() const;

        // Sparse offsets from the procedural heightfield, indexed row-major.
        using SculptEdits = std::map<std::uint32_t, float>;
        [[nodiscard]] const SculptEdits &sculptEdits() const noexcept { return sculptEdits_; }
        void setSculptEdits(SculptEdits edits);
        void clearSculpt();
        // Adds a smooth radial height offset in metres. Returns true if a sample changed.
        bool sculpt(glm::vec2 center, float radius, float amount);
        // Sparse painted wear 0..1 per sample, row-major like the sculpt
        // edits: trodden bare ground (trails, pitches) that the surface shows
        // as worn dirt and the grass leaves open. No effect on the shape.
        using WearPaint = std::map<std::uint32_t, float>;
        [[nodiscard]] const WearPaint &wearPaint() const noexcept { return wear_; }
        void setWearPaint(WearPaint wear);
        // Bilinear wear at a world point; 0 where nothing is painted.
        [[nodiscard]] float wearAt(float x, float z) const;
        // Nearest ray intersection with the actual heightfield triangles.
        [[nodiscard]] std::optional<glm::vec3> raycast(glm::vec3 origin, glm::vec3 direction) const;

        // Ground for the physics simulation: inside the square only.
        [[nodiscard]] bool sampleSurface(float x, float z, float &height, glm::vec3 &normal) const override;

    private:
        void changed();
        void generate() const;

        float size_{2048.0f};
        int resolution_{513};
        float height_{140.0f};
        float hillScale_{700.0f};
        int seed_{1};
        float flatRadius_{40.0f};
        float ruggedness_{0.0f};
        std::array<std::string, 8> layers_;
        float rockAngle_{34.0f};
        float cliffAngle_{50.0f};
        float peakLine_{1.0f};
        uint64_t surfaceVersion_{1};
        uint64_t version_{1};
        SculptEdits sculptEdits_;
        WearPaint wear_;
        std::vector<float> wearDense_;   // resolution^2 when wear_ is set, else empty
        mutable std::vector<float> heights_;
        mutable uint64_t generated_{0};
    };

    // Trees scattered over the parent Terrain from a model whose nodes are
    // named "<variant>_LOD<n>..." (LOD0 nearest). Thousands draw instanced,
    // by distance band; the farthest LOD is usually a billboard.
    class ForestInstance final : public Instance {
    public:
        explicit ForestInstance(std::string name = "Forest");

        [[nodiscard]] const std::string &treeAsset() const noexcept { return treeAsset_; }
        void setTreeAsset(std::string assetId);
        [[nodiscard]] int count() const noexcept { return count_; }
        void setCount(int trees);
        [[nodiscard]] int seed() const noexcept { return seed_; }
        void setSeed(int seed);
        [[nodiscard]] float minScale() const noexcept { return minScale_; }
        void setMinScale(float scale);
        [[nodiscard]] float maxScale() const noexcept { return maxScale_; }
        void setMaxScale(float scale);
        // Degrees: no trees on steeper ground.
        [[nodiscard]] float maxSlope() const noexcept { return maxSlope_; }
        void setMaxSlope(float degrees);
        // Metres around the origin left clear.
        [[nodiscard]] float clearRadius() const noexcept { return clearRadius_; }
        void setClearRadius(float metres);
        // Where each LOD gives way to the next, and where trees stop.
        [[nodiscard]] float lod1Distance() const noexcept { return lod1Distance_; }
        void setLod1Distance(float metres);
        [[nodiscard]] float lod2Distance() const noexcept { return lod2Distance_; }
        void setLod2Distance(float metres);
        [[nodiscard]] float billboardDistance() const noexcept { return billboardDistance_; }
        void setBillboardDistance(float metres);
        [[nodiscard]] float drawDistance() const noexcept { return drawDistance_; }
        void setDrawDistance(float metres);
        // Metres of tip sway per m/s of wind.
        [[nodiscard]] float windSway() const noexcept { return windSway_; }
        void setWindSway(float value);
        // Metres the outer branches flutter per m/s of wind.
        [[nodiscard]] float leafFlutter() const noexcept { return leafFlutter_; }
        void setLeafFlutter(float value);

        struct Tree {
            glm::vec3 position;
            float yaw;
            float scale;
            // Any number: drawn as model variant (variant % variant count).
            uint32_t variant;
        };
        // Placement over the parent Terrain (empty without one), redone
        // when either changes.
        [[nodiscard]] const std::vector<Tree> &trees() const;
        // The last placement as it stands, without redoing it.
        [[nodiscard]] const std::vector<Tree> &placedTrees() const noexcept { return trees_; }
        // Trunks near a point (horizontal distance), for collision.
        [[nodiscard]] std::vector<Tree> treesNear(glm::vec3 position, float radius) const;
        // A hand-placed tree, kept alongside the scattered ones (Count 0 for
        // a forest of placed trees only). Its height follows the Terrain.
        void placeTree(glm::vec2 position, float scale, float yaw, uint32_t variant);
        void clearPlacedTrees();
        [[nodiscard]] std::size_t placedTreeCount() const noexcept { return placed_.size(); }
        // The hand-placed trees alone (saved with the scene); y is unused.
        [[nodiscard]] const std::vector<Tree> &handPlacedTrees() const noexcept { return placed_; }
        void setHandPlacedTrees(std::vector<Tree> trees);
        // Metres of trunk radius per unit of tree scale.
        static constexpr float kTrunkRadius = 0.35f;

        [[nodiscard]] uint64_t version() const noexcept { return version_; }

    private:
        void changed() { ++version_; }
        void place() const;

        std::string treeAsset_{"builtin:birch"};
        int count_{4000};
        int seed_{7};
        float minScale_{0.8f};
        float maxScale_{1.3f};
        float maxSlope_{32.0f};
        float clearRadius_{25.0f};
        float lod1Distance_{35.0f};
        float lod2Distance_{80.0f};
        float billboardDistance_{170.0f};
        float drawDistance_{1600.0f};
        float windSway_{0.1f};
        float leafFlutter_{0.035f};
        uint64_t version_{1};
        mutable std::vector<Tree> trees_;
        // Hand-placed: x, z, scale, yaw (y is taken from the Terrain).
        std::vector<Tree> placed_;
        // What the placement was made for.
        mutable uint64_t placedVersion_{0};
        mutable uint64_t placedTerrainVersion_{0};
        mutable const Instance *placedTerrain_{};
    };

    // Procedural grass over the parent Terrain, around the camera: dense
    // fine grass near, taller tussocks and wildflowers in patches, and a
    // sparser carpet further out.
    class GrassInstance final : public Instance {
    public:
        explicit GrassInstance(std::string name = "Grass");

        // Clumps per square metre near the camera (each clump is ~30 blades).
        [[nodiscard]] float density() const noexcept { return density_; }
        void setDensity(float clumps);
        // Metres around the camera that grass is drawn.
        [[nodiscard]] float radius() const noexcept { return radius_; }
        void setRadius(float metres);
        // Blade height in metres.
        [[nodiscard]] float bladeHeight() const noexcept { return bladeHeight_; }
        void setBladeHeight(float metres);
        [[nodiscard]] const glm::vec3 &color() const noexcept { return color_; }
        void setColor(glm::vec3 color);
        [[nodiscard]] float windSway() const noexcept { return windSway_; }
        void setWindSway(float value);
        [[nodiscard]] float maxSlope() const noexcept { return maxSlope_; }
        void setMaxSlope(float degrees);
        // 0..1: how many wildflowers grow in their drifts.
        [[nodiscard]] float flowers() const noexcept { return flowers_; }
        void setFlowers(float amount);
        [[nodiscard]] int seed() const noexcept { return seed_; }
        void setSeed(int seed);
        // Ephemeral pressure and staining, replaced by the caller each frame.
        struct Interaction { glm::vec3 position; float radius; float pressure; bool blood; };
        struct Response { float pressure{}; float blood{}; glm::vec2 direction{}; };
        void addInteraction(glm::vec3 position, float radius, float pressure, bool blood);
        void clearInteractions() noexcept { interactions_.clear(); }
        [[nodiscard]] const std::vector<Interaction> &interactions() const noexcept { return interactions_; }
        [[nodiscard]] static Response responseAt(glm::vec3 position, const std::vector<Interaction> &interactions);
        // Blood that has landed on the blades and stays there (unlike an
        // interaction, which lasts one frame): every clump within `radius` of
        // `position` is stained by `amount` (0..1, adding up to 1). Baked into
        // the clumps of the tiles it touches, so it costs nothing per frame.
        // At most kMaxStains are kept; the oldest go first.
        static constexpr std::size_t kMaxStains = 512;
        struct Stain { glm::vec3 position; float radius; float amount; uint32_t serial; };
        void addStain(glm::vec3 position, float radius, float amount);
        void clearStains();
        [[nodiscard]] const std::vector<Stain> &stains() const noexcept { return stains_; }
        // Serial of the newest stain (0 while none was ever added).
        [[nodiscard]] uint32_t stainSerial() const noexcept { return stainSerial_; }
        // Bumped whenever stains are taken away (cleared, or the oldest
        // evicted), so tiles reapply them from scratch.
        [[nodiscard]] uint32_t stainEpoch() const noexcept { return stainEpoch_; }
        // Bumped by every change that moves or reshapes the grass.
        [[nodiscard]] uint64_t version() const noexcept { return version_; }

    private:
        std::vector<Interaction> interactions_;
        std::vector<Stain> stains_;
        uint32_t stainSerial_{0};
        uint32_t stainEpoch_{0};
        float density_{14.0f};
        float radius_{70.0f};
        float bladeHeight_{0.4f};
        glm::vec3 color_{0.44f, 0.54f, 0.24f};
        float windSway_{0.035f};
        float maxSlope_{38.0f};
        float flowers_{0.25f};
        int seed_{3};
        uint64_t version_{1};
    };
}

#endif // YORK_ENGINE_LANDSCAPE_INSTANCES_HXX
