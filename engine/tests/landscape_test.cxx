#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include <glm/gtc/quaternion.hpp>
#include <glm/gtx/quaternion.hpp>

#include "engine/core/engine.hxx"
#include "engine/core/world/world.hxx"
#include "engine/project/project.hxx"
#include "engine/reflection/reflection.hxx"
#include "engine/render/environment_instances.hxx"
#include "engine/render/landscape_instances.hxx"
#include "engine/render/landscape.hxx"
#include "engine/render/part_instance.hxx"
#include "engine/render/vegetation_assets.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/scripting/luau_runtime.hxx"

// Terrain heights and normals, Forest placement, the Luau API, and (when a
// GPU is available) one rendered frame of hills, firs and grass. With
// YORK_CAPTURE_DIR set the frame is written there as a PPM.
namespace {
    using namespace york;
    using namespace york::engine;
    constexpr int kSkip = 77;

    void check(const bool condition, const std::string &message) {
        if (!condition)
            throw std::runtime_error(message);
    }

    void testTerrain() {
        World world;
        auto &terrain = static_cast<TerrainInstance &>(world.addChild(std::make_unique<TerrainInstance>()));
        terrain.setSize(1024.0f);
        terrain.setResolution(257);
        terrain.setHeight(100.0f);
        terrain.setHillScale(300.0f);
        const std::vector<float> &heights = terrain.heights();
        check(heights.size() == 257u * 257u, "heightfield size");
        float low = 1e9f, high = -1e9f;
        for (const float h : heights) {
            low = std::min(low, h);
            high = std::max(high, h);
        }
        check(std::abs(low) < 1e-3f && std::abs(high - 100.0f) < 1e-2f, "relief spans 0..Height, got " +
                                                                          std::to_string(low) + ".." + std::to_string(high));
        // Grid points match the heightfield; between them it interpolates.
        const float spacing = 1024.0f / 256.0f;
        const float x = -512.0f + 100.0f * spacing;
        const float z = -512.0f + 37.0f * spacing;
        check(std::abs(terrain.heightAt(x, z) - heights[37u * 257u + 100u]) < 1e-3f, "grid height");
        const float mid = terrain.heightAt(x + spacing * 0.25f, z + spacing * 0.25f);
        const float a = heights[37u * 257u + 100u], b = heights[37u * 257u + 101u], c = heights[38u * 257u + 100u];
        check(std::abs(mid - (a + (b - a) * 0.25f + (c - a) * 0.25f)) < 1e-3f, "triangle interpolation");
        // Flat spawn area.
        const float centre = terrain.heightAt(0.0f, 0.0f);
        for (const float r : {5.0f, 15.0f, 30.0f})
            check(std::abs(terrain.heightAt(r, 0.0f) - centre) < 0.5f, "spawn area is flat at r=" + std::to_string(r));
        const glm::vec3 up = terrain.normalAt(0.0f, 0.0f);
        check(up.y > 0.999f, "flat ground faces up");
        // A normal agrees with the slope it is taken on.
        const glm::vec3 n = terrain.normalAt(200.0f, -150.0f);
        const float e = 0.5f;
        const float slopeX = (terrain.heightAt(200.0f + e, -150.0f) - terrain.heightAt(200.0f - e, -150.0f)) / (2 * e);
        check(std::abs(-n.x / n.y - slopeX) < 0.05f, "normal matches slope");
        const uint64_t version = terrain.version();
        const float before = terrain.heightAt(200.0f, -150.0f);
        terrain.setSeed(99);
        check(terrain.heightAt(200.0f, -150.0f) != before, "a new seed regenerates the hills");
        check(terrain.version() != version, "changes bump the version");
        const float ground = terrain.heightAt(0.0f, 0.0f);
        const float distant = terrain.heightAt(100.0f, 0.0f);
        const auto originalVersion = terrain.version();
        check(terrain.sculpt({0, 0}, 32.0f, 10.0f), "brush edits samples");
        check(std::abs(terrain.heightAt(0, 0) - ground - 10.0f) < 1e-3f, "brush raises centre");
        check(terrain.heightAt(100, 0) == distant, "brush leaves distant samples alone");
        check(terrain.version() != originalVersion, "brush invalidates landscape");
        const auto hit = terrain.raycast({0, ground + 100.0f, 0}, {0, -1, 0});
        check(hit && std::abs(hit->y - terrain.heightAt(0, 0)) < 1e-3f, "ray hits sculpted surface");
        check(!terrain.raycast({600, ground + 100, 0}, {0, -1, 0}), "ray misses terrain bounds");
        const auto angled = terrain.raycast({-100, ground + 100, 0}, {1, -1, 0});
        check(angled && std::abs(angled->y - terrain.heightAt(angled->x, angled->z)) < 1e-3f,
              "angled ray hits terrain triangle");
        check(terrain.sculpt({0, 0}, 32.0f, -10.0f), "brush lowers terrain");
        check(std::abs(terrain.heightAt(0, 0) - ground) < 1e-3f, "lower brush restores centre");
        terrain.sculpt({0, 0}, 32.0f, 10.0f);
        bool rejectedResolution = false;
        try { terrain.setResolution(65); } catch (const std::invalid_argument &) { rejectedResolution = true; }
        check(rejectedResolution, "resolution change preserves sculpt edits");
        terrain.clearSculpt();
        check(std::abs(terrain.heightAt(0, 0) - ground) < 1e-3f, "clear restores procedural terrain");
    }

    void testForest() {
        World world;
        auto &terrain = static_cast<TerrainInstance &>(world.addChild(std::make_unique<TerrainInstance>()));
        terrain.setSize(1024.0f);
        terrain.setResolution(257);
        auto forest = std::make_unique<ForestInstance>();
        forest->setCount(500);
        forest->setClearRadius(40.0f);
        forest->setMaxSlope(25.0f);
        ForestInstance &trees = *forest;
        check(trees.trees().empty(), "no trees without a Terrain");
        terrain.addChild(std::move(forest));
        const auto placed = trees.trees();
        check(placed.size() > 400, "most trees placed, got " + std::to_string(placed.size()));
        const float minY = std::cos(glm::radians(25.0f));
        for (const auto &tree : placed) {
            check(std::hypot(tree.position.x, tree.position.z) >= 40.0f, "clear radius kept");
            check(std::abs(tree.position.y - (terrain.heightAt(tree.position.x, tree.position.z) - 0.1f)) < 1e-3f,
                  "trees stand on the ground");
            check(terrain.normalAt(tree.position.x, tree.position.z).y >= minY - 1e-4f, "not on steep ground");
            check(tree.scale >= trees.minScale() && tree.scale <= trees.maxScale(), "scale in range");
        }
        // Deterministic, and re-placed on change.
        check(trees.trees().front().position == placed.front().position, "same seed, same forest");
        trees.setSeed(8);
        check(trees.trees().front().position != placed.front().position, "a new seed moves the trees");
        const auto &tree = trees.trees().front();
        const auto near = trees.treesNear(tree.position + glm::vec3{0.5f, 0, 0}, 1.0f);
        check(!near.empty(), "treesNear finds a trunk next to it");

        // Hand-placed trees stand on the ground, even inside the clearing.
        const std::size_t scattered = trees.trees().size();
        trees.placeTree({3.0f, -4.0f}, 1.2f, 0.5f, 2);
        check(trees.trees().size() == scattered + 1, "a placed tree is added");
        const auto placedNear = trees.treesNear({3.0f, 0.0f, -4.0f}, 0.5f);
        check(placedNear.size() == 1 && std::abs(placedNear[0].position.y - (terrain.heightAt(3.0f, -4.0f) - 0.1f)) < 1e-3f,
              "a placed tree follows the terrain height");
        trees.clearPlacedTrees();
        check(trees.trees().size() == scattered, "placed trees can be cleared");

        // Not-a-number queries answer for the centre instead of reading
        // off the grid.
        const float nan = std::numeric_limits<float>::quiet_NaN();
        check(std::isfinite(terrain.heightAt(nan, 5.0f)) && std::isfinite(terrain.normalAt(5.0f, nan).y),
              "NaN height queries stay in bounds");

        // Grass edits bump its version (the renderer rebuilds its tiles).
        GrassInstance grass;
        const uint64_t grassVersion = grass.version();
        grass.setDensity(80.0f);
        check(grass.version() != grassVersion && grass.density() == 80.0f, "grass supports denser growth");
        grass.addInteraction({0, 2, 0}, 1.0f, 0.8f, false);
        grass.addInteraction({0.5f, 2, 0}, 0.5f, 0.6f, true);
        const auto limb = GrassInstance::responseAt({0.25f, 2, 0}, grass.interactions());
        check(limb.pressure > 0.5f && limb.direction.x > 0.9f && limb.blood > 0.0f,
              "limbs bend grass and blood stains it");
        check(GrassInstance::responseAt({5, 2, 0}, grass.interactions()).pressure == 0.0f,
              "interactions remain local");
        grass.clearInteractions();
        check(grass.interactions().empty(), "grass interactions clear");
    }

    // Exercise the real grass batching path without opening a window or GPU.
    void testBuiltinVegetation() {
        for (const auto id : {"builtin:birch", "builtin:small-tree"}) {
            const auto tree = loadBuiltinTree(id);
            check(tree.objects.size() == 24 && treeCollisionModels(id).size() == 3,
                  "built-in tree has three variants with wood and foliage at all four LODs");
            check(std::ranges::any_of(tree.objects, [](const auto &part) {
                return part.name.ends_with("_LOD0_leaves");
            }), "compressed leaf mesh retains its authored LOD name");
        }

        World world;
        physics::Simulation physics{world};
        Landscape landscape{world, &physics};
        auto &terrain = static_cast<TerrainInstance &>(world.addChild(std::make_unique<TerrainInstance>()));
        terrain.setHeight(0.0f);
        auto &forest = static_cast<ForestInstance &>(terrain.addChild(std::make_unique<ForestInstance>()));
        forest.setCount(0);
        forest.placeTree({3.0f, 0.0f}, 1.0f, 0.0f, 0U);
        auto &actor = static_cast<Part &>(world.addChild(std::make_unique<Part>(Part::Shape::Capsule)));
        actor.setBodyMode(physics::BodyMode::Dynamic);
        actor.setLocalPFrame({{0.0f, 0.5f, 0.0f}});
        const std::size_t before = physics.bodyCount();
        landscape.updateTreePhysics(0.25f);
        check(physics.bodyCount() == before + 1, "nearby tree registers a compound static body");
        actor.setLocalPFrame({{50.0f, 0.5f, 0.0f}});
        landscape.updateTreePhysics(0.25f);
        check(physics.bodyCount() == before, "distant tree body leaves the simulation");
    }

    void testGrassBatches() {
        World world;
        auto &terrain = static_cast<TerrainInstance &>(world.addChild(std::make_unique<TerrainInstance>()));
        terrain.setSize(32);
        terrain.setResolution(65);
        terrain.setHeight(0);
        auto plant = std::make_unique<GrassInstance>();
        GrassInstance &grass = *plant;
        grass.setRadius(4);
        grass.setFlowers(0);
        grass.setDensity(8);
        terrain.addChild(std::move(plant));
        Landscape landscape{world};
        uint64_t id = 1;
        landscape.setGpu([&](const types::VisualAssetBundle &bundle) {
            render::SceneAssetHandles result;
            result.bundle = id++;
            for (std::size_t i = 0; i < bundle.meshes.size(); ++i) result.meshes.push_back({id++});
            return result;
        }, [](render::SceneAssetHandles) {}, {});
        std::vector<render::RenderItem> items;
        std::vector<render::InstanceBatch> batches;
        const auto buildAt = [&](const glm::vec3 camera) {
            items.clear();
            batches.clear();
            landscape.build(glm::mat4{1.0f}, camera, items, batches);
        };
        const auto build = [&] { buildAt({0, 1, 0}); };
        // Clumps drawn this frame (each batch draws a rank-sorted prefix).
        const auto count = [&] {
            std::size_t total = 0;
            for (const auto &batch : batches) total += batch.grassCount;
            return total;
        };
        const auto keys = [&] {
            std::vector<uint64_t> result;
            for (const auto &batch : batches) result.push_back(batch.residentKey);
            std::ranges::sort(result);
            return result;
        };
        for (int i = 0; i < 4; ++i)
            build();
        const std::size_t low = count();
        grass.setDensity(80);
        build();
        check(count() > 0 && count() < low * 8, "dense grass tiles build across several frames");
        for (int i = 1; i < 4; ++i)
            build();
        check(low > 0 && count() > low * 8, "settled near grass density increases tenfold");
        check(!batches.empty(), "grass batches produced");
        for (const auto &batch : batches) {
            check(batch.grassShader && batch.transforms.empty() && !batch.grassClumps.empty(),
                  "grass batches carry compact clumps, not matrices");
            check(batch.residentKey != 0 && batch.grassFrame != nullptr && batch.grassCount <= batch.grassClumps.size(),
                  "grass batches name their resident list and frame data");
            check(std::ranges::is_sorted(batch.grassClumps, {}, &render::GrassClump::rank),
                  "grass lists are rank-sorted so distance LOD draws a prefix");
        }
        // Unchanged tiles keep their keys: the renderer uploads them once.
        const auto settled = keys();
        build();
        check(keys() == settled, "unchanged grass tiles keep their residency keys");

        // Distance LOD: seen from 30 m up, the same tiles draw a thin prefix.
        const std::size_t close = count();
        buildAt({0, 30, 0});
        check(count() > 0 && count() * 10 < close, "distant grass is thinned to a rank prefix");

        // Trampling and blood reach the frame data, never the resident clumps.
        build();
        const glm::vec3 root{batches.front().grassClumps.front().positionYaw};
        grass.addInteraction(root, 0.5f, 0.8f, true);
        build();
        const render::GrassFrameData &frame = *batches.front().grassFrame;
        check(frame.touchCount == 1 && glm::vec3{frame.touch[0]} == root && frame.touch[0].w == 0.5f &&
              frame.touchInfo[0].x == 0.8f && frame.touchInfo[0].y == 1.0f,
              "blood interaction reaches the grass frame data");
        check(keys() == settled, "trampling does not re-upload grass tiles");
        grass.clearInteractions();
        build();
        check(batches.front().grassFrame->touchCount == 0, "grass presses clear with the interactions");

        // Stains: blood that lands stays, baked into the clumps of the tiles
        // it touches; only those re-upload, and the tint index is kept.
        const auto bloodAt = [&](const glm::vec3 at, const float within = 0.05f) {
            uint32_t most = 0;
            for (const auto &batch : batches)
                for (const auto &c : batch.grassClumps)
                    if (glm::distance(glm::vec2{c.positionYaw.x, c.positionYaw.z}, glm::vec2{at.x, at.z}) < within)
                        most = std::max(most, (c.tint >> 8U) & 0xFFU);
            return most;
        };
        const auto tintsAt = [&](const glm::vec3 at) {
            std::vector<uint32_t> result;
            for (const auto &batch : batches)
                for (const auto &c : batch.grassClumps)
                    if (glm::distance(glm::vec2{c.positionYaw.x, c.positionYaw.z}, glm::vec2{at.x, at.z}) < 0.05f)
                        result.push_back(c.tint & 0xFFU);
            return result;
        };
        build();
        const auto before = keys();
        const auto tintsBefore = tintsAt(root);
        check(bloodAt(root) == 0, "grass starts unstained");
        grass.addStain(root, 0.3f, 0.5f);
        build();
        const uint32_t once = bloodAt(root);
        check(once > 60, "a stain bakes blood into the clumps it lands on");
        check(tintsAt(root) == tintsBefore, "a stain keeps each clump's tint index");
        std::size_t changed = 0;
        const auto after = keys();
        for (const uint64_t key : after) changed += std::ranges::find(before, key) == before.end() ? 1 : 0;
        check(changed > 0 && changed < after.size(), "only the tiles a stain touches are re-uploaded");
        const auto stained = keys();
        build();
        check(keys() == stained && bloodAt(root) == once, "a baked stain stays without re-uploading");
        grass.addStain(root, 0.3f, 0.5f);
        build();
        check(bloodAt(root) > once, "more blood on the same spot soaks it further");
        grass.clearStains();
        build();
        check(bloodAt(root) == 0, "clearing stains takes the blood off again");
        // A long fight fills the FIFO. Losing a distant stain must not
        // invalidate the residency of a tile whose stain is still present.
        const glm::vec3 farAway{100, 0, 100};
        grass.addStain(farAway, 0.1f, 1.0f);
        grass.addStain(root, 0.3f, 0.5f);
        for (std::size_t i = 2; i < GrassInstance::kMaxStains; ++i)
            grass.addStain(farAway, 0.1f, 1.0f);
        build();
        const auto full = keys();
        grass.addStain(farAway, 0.1f, 1.0f);
        build();
        check(keys() == full && bloodAt(root) == once, "unrelated stain eviction keeps resident grass");
        grass.addStain(farAway, 0.1f, 1.0f);
        build();
        check(bloodAt(root) == 0, "evicting the local stain removes its contribution");
        grass.clearStains();
        // Tiles rebuilt after the stain landed (the grass was changed) get it again.
        grass.addStain(root, 0.3f, 1.0f);
        build();
        grass.setDensity(40);
        build();
        check(bloodAt(root, 0.25f) > 100, "rebuilt grass tiles bake the stains they missed");
    }

    void testLuau() {
        World world;
        LuauRuntime runtime{world, std::chrono::milliseconds{2000}};
        const std::string result = runtime.execute(R"lua(
            local terrain = Instance.new("Terrain")
            terrain.Size = 512
            terrain.Resolution = 129
            terrain.Height = 60
            terrain.Parent = game.World
            assert(terrain.Height == 60, "Height reads back")
            local h = terrain:GetHeight(100, -50)
            assert(type(h) == "number" and h >= 0 and h <= 60, "GetHeight in range: " .. tostring(h))
            local n = terrain:GetNormal(0, 0)
            assert(n.Y > 0.99, "flat centre")
            local forest = Instance.new("Forest")
            forest.Count = 200
            forest.Parent = terrain
            local first = nil
            for _, x in { -200, -100, 100, 200 } do
                for _, z in { -200, -100, 100, 200 } do
                    local found = forest:GetTreesNear(Vector3.new(x, 0, z), 80)
                    if #found > 0 then first = found[1] end
                end
            end
            assert(first ~= nil, "some trees near the sample points")
            assert(first.Radius > 0, "trunk radius")
            local grass = Instance.new("Grass")
            grass.Density = 80
            grass.Parent = terrain
            assert(grass.Density == 80)
            grass:Interact(Vector3.new(0, 0, 0), 0.3, 0.8, true)
            grass:ClearInteractions()
            assert(not pcall(function() grass:Interact(Vector3.new(0, 0, 0), 0, 1) end), "invalid interaction rejected")
            assert(not pcall(function() return terrain:GetHeight(0 / 0, 1) end), "GetHeight rejects NaN")
            forest:PlaceTree(Vector3.new(1, 0, 1), 1.1, 0.3, 4)
            assert(#forest:GetTreesNear(Vector3.new(1, 0, 1), 0.2) >= 1, "PlaceTree adds a tree")
            grass.Color = Color3.new(0.2, 0.6, 0.1)
            assert(math.abs(grass.Color.G - 0.6) < 1e-4, "Grass.Color reads back")
            assert(terrain.Size == 512, "Terrain.Size reads back")
            local part = Instance.new("Part")
            part.Size = Vector3.new(2, 3, 4)
            assert(part.Size == Vector3.new(2, 3, 4), "Part.Size still works")
        )lua", "landscape.luau");
        check(result.empty(), "Luau: " + result);
    }

    // Bodies resting on terrain sit on heightAt whatever their shape, size or
    // attitude. (The ground patch under each collider was once built with
    // its height and width swapped, so the surface sat (footprint - 1) / 2
    // off: 0.15 m low under a small ball, higher under longer limbs.)
    void testTerrainContact() {
        World world;
        physics::Simulation simulation{world};
        auto &terrain = static_cast<TerrainInstance &>(world.addChild(std::make_unique<TerrainInstance>()));
        terrain.setSize(1024.0f);
        terrain.setResolution(257);
        terrain.setHeight(100.0f);
        terrain.setHillScale(300.0f);
        struct Probe {
            Part *part;
            float bottom; // centre to lowest point once resting
            const char *name;
        };
        std::vector<Probe> probes;
        const auto drop = [&](const Part::Shape shape, const glm::vec3 size, const glm::quat rotation, const float x,
                              const float bottom, const char *name) {
            auto part = std::make_unique<Part>();
            Part *raw = part.get();
            raw->setShape(shape);
            raw->setSize(size);
            raw->setBodyMode(physics::BodyMode::Dynamic);
            raw->setLocalPFrame({.position = {x, terrain.heightAt(x, 2.0f) + bottom + 0.2f, 2.0f}, .rotation = rotation});
            world.addChild(std::move(part));
            probes.push_back({raw, bottom, name});
        };
        const glm::quat upright{1.0f, 0.0f, 0.0f, 0.0f};
        const glm::quat lying = glm::angleAxis(glm::half_pi<float>(), glm::vec3{0.0f, 0.0f, 1.0f});
        drop(Part::Shape::Ball, glm::vec3{0.1f}, upright, -3.0f, 0.05f, "small ball");
        drop(Part::Shape::Capsule, {0.1f, 0.12f, 0.1f}, upright, -1.5f, 0.11f, "upright foot capsule");
        drop(Part::Shape::Capsule, {0.1f, 0.12f, 0.1f}, lying, 0.0f, 0.05f, "lying foot capsule");
        drop(Part::Shape::Capsule, {0.12f, 0.4f, 0.12f}, lying, 1.5f, 0.06f, "lying shin capsule");
        drop(Part::Shape::Box, {0.8f, 0.3f, 0.6f}, upright, 3.5f, 0.15f, "wide box");
        for (int i = 0; i < 180; ++i)
            simulation.step();
        for (const Probe &probe : probes) {
            const PFrame frame = probe.part->worldPFrame();
            const float ground = terrain.heightAt(frame.position.x, frame.position.z);
            const float gap = frame.position.y - probe.bottom - ground;
            check(std::abs(gap) < 0.02f, std::string{probe.name} + " rests on the terrain surface, gap " + std::to_string(gap));
        }
    }

    // The realism game's player against fake input: walks, jumps, lands, and
    // is pushed out of a trunk. It needs a Simulation: the player finds floors
    // and walls with raycasts.
    void testRealismPlayer() {
        World world;
        physics::Simulation simulation{world};
        LuauRuntime runtime{world, simulation, std::chrono::milliseconds{5000}};
        runtime.setModuleRoot(std::filesystem::path{YORK_REALISM_ASSETS} / "../../src");
        const std::string result = runtime.execute(R"lua(
            local Player = require("player")
            local terrain = Instance.new("Terrain")
            terrain.Size = 1024
            terrain.Resolution = 257
            terrain.Parent = game.World
            local forest = Instance.new("Forest")
            forest.Count = 3000
            forest.Parent = terrain
            local held = {}
            local pressed = {}
            local input = {
                GetMouseDelta = function() return Vector3.new(0, 0, 0) end,
                IsKeyDown = function(_, key) return held[key.Name] == true end,
                WasKeyPressed = function(_, key)
                    local p = pressed[key.Name]
                    pressed[key.Name] = nil
                    return p == true
                end,
            }
            local player = Player.new({
                terrain = terrain, forest = forest,
                position = Vector3.new(0, terrain:GetHeight(0, 0), 0), yaw = 0,
            })
            local start = player.position
            held.W = true
            for _ = 1, 120 do player:update(1 / 60, input) end
            local moved = start.z - player.position.z
            assert(moved > 6 and moved < 9, "walks about 4 m/s forward (-Z), moved " .. moved)
            assert(math.abs(player.position.y - terrain:GetHeight(player.position.x, player.position.z)) < 1e-3, "stays on the ground")
            held.W = nil
            for _ = 1, 30 do player:update(1 / 60, input) end
            pressed.Space = true
            local peak = 0
            for i = 1, 90 do
                player:update(1 / 60, input)
                peak = math.max(peak, player.position.y - terrain:GetHeight(player.position.x, player.position.z))
            end
            assert(peak > 0.6 and peak < 1.0, "jumps about 0.75 m, peak " .. peak)
            assert(player.grounded, "lands again")

            -- Walk straight at a trunk: the capsule stops outside it.
            local tree = forest:GetTreesNear(Vector3.new(200, 0, 200), 200)[1]
            assert(tree, "a tree to walk into")
            player.position = Vector3.new(tree.Position.x, terrain:GetHeight(tree.Position.x, tree.Position.z + 3), tree.Position.z + 3)
            player.velocity = Vector3.new(0, 0, 0)
            player.yaw = 0
            held.W = true
            for _ = 1, 120 do player:update(1 / 60, input) end
            local d = vector.magnitude(Vector3.new(player.position.x - tree.Position.x, 0, player.position.z - tree.Position.z))
            assert(d >= tree.Radius + 0.35 - 0.05, "kept outside the trunk, distance " .. d)
        )lua", "player_test.luau");
        check(result.empty(), "Luau: " + result);
    }

    void save(const render::CapturedImage &image, const std::string &name) {
        const char *directory = std::getenv("YORK_CAPTURE_DIR");
        if (directory == nullptr)
            return;
        std::ofstream file{std::filesystem::path{directory} / (name + ".ppm"), std::ios::binary};
        file << "P6\n" << image.extent.width << ' ' << image.extent.height << "\n255\n";
        const bool bgra = image.format == vk::Format::eB8G8R8A8Srgb || image.format == vk::Format::eB8G8R8A8Unorm;
        for (std::size_t i = 0; i < static_cast<std::size_t>(image.extent.width) * image.extent.height; ++i) {
            const uint8_t *p = image.pixels.data() + i * 4;
            file.put(static_cast<char>(bgra ? p[2] : p[0])).put(static_cast<char>(p[1])).put(static_cast<char>(bgra ? p[0] : p[2]));
        }
    }

    int testRender() {
        std::unique_ptr<Engine> engine;
        try {
            engine = std::make_unique<Engine>(EngineConfig{.windowWidth = 320, .windowHeight = 240,
                                                           .windowTitle = "LandscapeTest", .windowVisible = false});
            engine->initialize();
        } catch (const std::exception &error) {
            std::cerr << "skipping render, no window or device: " << error.what() << '\n';
            return kSkip;
        }
        const std::filesystem::path assets = YORK_REALISM_ASSETS;
        engine->setAssetLocator([assets](const std::string_view id) -> std::optional<std::filesystem::path> {
            if (id == "firs") return assets / "fir_trees/fir_trees.gltf";
            if (id == "human") return assets / "human_male.glb";
            return std::nullopt;
        });

        // The rigged human imports with its skin and clips.
        check(engine->skinForAsset("human") != nullptr, "human_male.glb is skinned");
        const auto clips = engine->animationClipNames("human");
        for (const char *name : {"Idle", "Walk", "JumpingJacks", "Squat", "Wave"})
            check(std::find(clips.begin(), clips.end(), name) != clips.end(), std::string{"human clip "} + name);

        World &world = engine->world();
        auto &sky = static_cast<SkyInstance &>(world.addChild(std::make_unique<SkyInstance>()));
        sky.setClockTime(15.5f);
        world.addChild(std::make_unique<AtmosphereInstance>());
        auto &terrain = static_cast<TerrainInstance &>(world.addChild(std::make_unique<TerrainInstance>()));
        terrain.setSize(1024.0f);
        terrain.setResolution(257);
        terrain.setHeight(70.0f);
        terrain.setHillScale(350.0f);
        auto forest = std::make_unique<ForestInstance>();
        forest->setTreeAsset("firs");
        forest->setCount(3000);
        forest->setClearRadius(18.0f);
        ForestInstance &trees = *forest;
        terrain.addChild(std::move(forest));
        terrain.addChild(std::make_unique<GrassInstance>());

        CameraInstance *camera = engine->defaultCamera();
        const glm::vec3 eye{0.0f, terrain.heightAt(0.0f, 0.0f) + 1.7f, 0.0f};
        const glm::vec3 target{30.0f, eye.y - 0.5f, -60.0f};
        camera->setLocalPFrame({.position = eye, .rotation = glm::quatLookAtRH(glm::normalize(target - eye), {0, 1, 0})});
        camera->setPerspective(glm::radians(70.0f), 0.1f, 5000.0f);

        engine->visualEngine().setViewportExtent(vk::Extent2D{480, 270});
        for (int i = 0; i < 4; ++i) {
            engine->step(1.0f / 60.0f);
            engine->render();
        }
        check(!trees.trees().empty(), "trees placed for the frame");
        const render::CapturedImage image = engine->visualEngine().captureViewport();
        save(image, "landscape");
        // Something greenish or dark (trees, grass) in the lower half.
        int foliage = 0;
        const bool bgra = image.format == vk::Format::eB8G8R8A8Srgb || image.format == vk::Format::eB8G8R8A8Unorm;
        for (uint32_t y = image.extent.height / 2; y < image.extent.height; ++y)
            for (uint32_t x = 0; x < image.extent.width; ++x) {
                const uint8_t *p = image.pixels.data() + (static_cast<std::size_t>(y) * image.extent.width + x) * 4;
                const int r = bgra ? p[2] : p[0], g = p[1], b = bgra ? p[0] : p[2];
                if (g > r && g > b) ++foliage;
            }
        std::cout << "green pixels below the horizon: " << foliage << '\n';
        check(foliage > static_cast<int>(image.extent.width * image.extent.height / 10), "ground is green");
        return 0;
    }

    // Boots a project offscreen, runs it for `seconds`, and captures the
    // last frame as "<name>.ppm" (YORK_CAPTURE_DIR).
    int runProject(const std::filesystem::path &manifest, const float seconds, const std::string &snippet = {},
                   const std::string &captureName = {}) {
        const Project project = ProjectManager::open(manifest);
        // YORK_BENCH_SIZE=<width>x<height> renders at a real window's size, so
        // fill-rate costs show up in the frame times (default 640x360).
        uint32_t width = 640, height = 360;
        if (const char *size = std::getenv("YORK_BENCH_SIZE")) {
            unsigned w = 0, h = 0;
            if (std::sscanf(size, "%ux%u", &w, &h) == 2 && w > 0 && h > 0)
                width = w, height = h;
        }
        Engine engine{EngineConfig{.windowWidth = static_cast<int>(width), .windowHeight = static_cast<int>(height),
                                   .windowTitle = "LandscapeTest",
                                   .moduleRoot = project.resolve("src"), .windowVisible = false,
                                   .scriptExecutionBudget = std::chrono::milliseconds{20000}}};
        engine.initialize();
        engine.visualEngine().setViewportExtent(vk::Extent2D{width, height});
        const auto started = std::chrono::steady_clock::now();
        const std::string diagnostic = engine.startProject(project);
        check(diagnostic.empty(), "entry script: " + diagnostic);
        // A test hook: Luau run after the entry script (aim the camera...).
        if (!snippet.empty()) {
            const std::string extra = engine.scripting().execute(snippet, "snippet.luau");
            check(extra.empty(), "snippet: " + extra);
        }
        std::cout << "started in " << std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count()
                  << " s\n";
        const int frames = std::max(1, static_cast<int>(seconds * 60.0f));
        double worst = 0.0, total = 0.0;
        std::vector<double> times;
        times.reserve(static_cast<std::size_t>(frames));
        for (int i = 0; i < frames; ++i) {
            const auto begin = std::chrono::steady_clock::now();
            engine.step(1.0f / 60.0f);
            engine.render();
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
            if (i > 0) { worst = std::max(worst, ms); total += ms; times.push_back(ms); }
        }
        std::cout << "frames " << frames << ", mean " << (frames > 1 ? total / (frames - 1) : 0.0) << " ms, worst " << worst
                  << " ms\n";
        // The spread is the stutter: a smooth run has p99 near p50.
        if (!times.empty()) {
            std::vector<double> sorted = times;
            std::sort(sorted.begin(), sorted.end());
            const auto at = [&](const double share) {
                return sorted[std::min(sorted.size() - 1, static_cast<std::size_t>(share * static_cast<double>(sorted.size())))];
            };
            const auto hitches = std::count_if(times.begin(), times.end(), [](const double ms) { return ms > 33.4; });
            std::cout << "p50 " << at(0.50) << " ms, p95 " << at(0.95) << " ms, p99 " << at(0.99) << " ms, frames over 33 ms "
                      << hitches << "\n";
        }
        save(engine.visualEngine().captureViewport(),
             captureName.empty() ? manifest.parent_path().filename().string() : captureName);
        return 0;
    }
}

int main(int argc, char **argv) {
    try {
        if (argc >= 3 && argc <= 5)
            return runProject(argv[1], std::stof(argv[2]), argc >= 4 ? argv[3] : "", argc >= 5 ? argv[4] : "");
        if (argc == 2 && std::string_view{argv[1]} == "--headless") {
            testBuiltinVegetation();
            testGrassBatches();
            testForest();
            testLuau();
            testTerrainContact();
            std::cout << "landscape headless ok\n";
            return 0;
        }
        testBuiltinVegetation();
        testGrassBatches();
        testTerrain();
        testForest();
        testLuau();
        testTerrainContact();
        testRealismPlayer();
        const int rendered = testRender();
        std::cout << "landscape ok" << (rendered == kSkip ? " (render skipped)" : "") << '\n';
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
