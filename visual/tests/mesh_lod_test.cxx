#include <cmath>
#include <cstdint>
#include <iostream>
#include <stdexcept>

#include "types/mesh_lod.hxx"
#include "types/vertex.hxx"

namespace {
    using namespace york::types;

    void check(bool condition, const char *message) {
        if (!condition) throw std::runtime_error(message);
    }

    // A UV sphere: dense, closed, with a UV seam, like a scanned rock.
    MeshData sphere(int rings, int segments, float radius) {
        MeshData m;
        for (int r = 0; r <= rings; ++r) {
            const float v = static_cast<float>(r) / rings;
            const float phi = v * 3.14159265f;
            for (int s = 0; s <= segments; ++s) {
                const float u = static_cast<float>(s) / segments;
                const float theta = u * 6.2831853f;
                const glm::vec3 n{std::sin(phi) * std::cos(theta), std::cos(phi), std::sin(phi) * std::sin(theta)};
                m.vertices.emplace_back(n * radius, n, glm::vec2{u, v}, glm::vec4{1, 0, 0, 1});
            }
        }
        for (int r = 0; r < rings; ++r) {
            for (int s = 0; s < segments; ++s) {
                const uint32_t a = r * (segments + 1) + s, b = a + segments + 1;
                for (uint32_t i : {a, b, a + 1, a + 1, b, b + 1}) m.indices.push_back(i);
            }
        }
        m.primitives.push_back({.firstIndex = 0, .indexCount = static_cast<uint32_t>(m.indices.size()), .materialIndex = 3u});
        return m;
    }

    void testSimplifiesDenseMesh() {
        const MeshData data = sphere(64, 96, 1.0f);
        const auto build = buildMeshLods(data);
        check(!build.lods.empty(), "dense mesh gets coarser levels");
        check(build.lods.size() <= 4, "at most four levels (a far one for free-border meshes)");
        MeshData tiled = data;
        tiled.lockLodBorders = true;  // terrain chunks: shared edges stay put
        check(buildMeshLods(tiled).lods.size() <= 3, "border-locked meshes keep at most three levels");
        check(build.indices.size() > data.indices.size(), "level indices are appended");
        // LOD 0 range is untouched.
        for (size_t i = 0; i < data.indices.size(); ++i)
            check(build.indices[i] == data.indices[i], "LOD 0 indices unchanged");

        uint32_t previous = data.primitives[0].indexCount;
        float previousError = 0.0f;
        for (const MeshLod &lod : build.lods) {
            check(lod.primitives.size() == 1, "one primitive per level");
            const auto &p = lod.primitives[0];
            check(p.materialIndex == 3u, "material preserved");
            check(p.indexCount % 3 == 0 && p.indexCount >= 3, "whole triangles");
            check(p.indexCount < previous, "each level is smaller");
            check(static_cast<uint64_t>(p.firstIndex) + p.indexCount <= build.indices.size(), "range inside the buffer");
            for (uint32_t i = 0; i < p.indexCount; ++i)
                check(build.indices[p.firstIndex + i] < data.vertices.size(), "indices address real vertices");
            check(lod.error >= previousError && lod.error > 0.0f, "error grows with each level");
            previous = p.indexCount;
            previousError = lod.error;
        }
        check(build.lods.back().primitives[0].indexCount * 4 <= data.indices.size(), "last level is under a quarter");
        std::cout << "  sphere " << data.indices.size() / 3 << " tris -> ";
        for (const MeshLod &lod : build.lods) std::cout << lod.primitives[0].indexCount / 3 << " (err " << lod.error << ") ";
        std::cout << "\n";
    }

    void testSkipsSmallAndSkinned() {
        check(buildMeshLods(sphere(6, 8, 1.0f)).lods.empty(), "tiny mesh gets no levels");
        MeshData skinned = sphere(64, 96, 1.0f);
        auto instanced = skinned;
        instanced.generateLods = false;
        const auto base = buildMeshLods(instanced);
        check(base.lods.empty() && base.indices == instanced.indices, "instanced upload keeps only authored indices");
        skinned.skin.resize(skinned.vertices.size());
        check(buildMeshLods(skinned).lods.empty(), "skinned mesh keeps full detail");
        check(buildMeshLods(MeshData{}).lods.empty(), "empty mesh is safe");
    }

    void testSmallPrimitiveKeepsLevelAbove() {
        // Two primitives: dense + tiny. The tiny one must reuse its own range.
        MeshData data = sphere(64, 96, 1.0f);
        const uint32_t base = static_cast<uint32_t>(data.vertices.size());
        const uint32_t firstTiny = static_cast<uint32_t>(data.indices.size());
        data.vertices.emplace_back(glm::vec3{5, 0, 0}, glm::vec3{0, 1, 0}, glm::vec2{0, 0}, glm::vec4{1, 0, 0, 1});
        data.vertices.emplace_back(glm::vec3{6, 0, 0}, glm::vec3{0, 1, 0}, glm::vec2{1, 0}, glm::vec4{1, 0, 0, 1});
        data.vertices.emplace_back(glm::vec3{5, 0, 1}, glm::vec3{0, 1, 0}, glm::vec2{0, 1}, glm::vec4{1, 0, 0, 1});
        for (uint32_t i : {base, base + 1, base + 2}) data.indices.push_back(i);
        data.primitives.push_back({.firstIndex = firstTiny, .indexCount = 3, .materialIndex = 7u});
        const auto build = buildMeshLods(data);
        check(!build.lods.empty(), "levels built");
        for (const MeshLod &lod : build.lods) {
            check(lod.primitives.size() == 2, "both primitives present");
            check(lod.primitives[1].firstIndex == firstTiny && lod.primitives[1].indexCount == 3, "tiny primitive unchanged");
            check(lod.primitives[1].materialIndex == 7u, "its material preserved");
        }
    }

    void testSelection() {
        const MeshData data = sphere(64, 96, 1.0f);
        const auto build = buildMeshLods(data);
        const float px = 935.0f;
        const auto &near = selectMeshLod(data.primitives, build.lods, 1.0f, 0.2f, px, 1.5f);
        check(&near == &data.primitives, "pressed against it draws full detail");
        const auto &far = selectMeshLod(data.primitives, build.lods, 1.0f, 800.0f, px, 1.5f);
        check(&far == &build.lods.back().primitives, "far away draws the coarsest level");
        size_t lastLevel = 0, rank = 0;
        for (float d : {2.0f, 5.0f, 12.0f, 30.0f, 80.0f, 300.0f}) {
            const auto &sel = selectMeshLod(data.primitives, build.lods, 1.0f, d, px, 1.5f);
            rank = &sel == &data.primitives ? 0 : 1;
            for (size_t i = 0; i < build.lods.size(); ++i) if (&sel == &build.lods[i].primitives) rank = i + 1;
            check(rank >= lastLevel, "level never gets finer as distance grows");
            lastLevel = rank;
        }
        // A bigger object needs a closer look for the same distance.
        const auto &big = selectMeshLod(data.primitives, build.lods, 20.0f, 100.0f, px, 1.5f);
        const auto &small = selectMeshLod(data.primitives, build.lods, 0.05f, 100.0f, px, 1.5f);
        check(big.size() == 1 && small.size() == 1, "selection returns whole primitive lists");
        check(big[0].indexCount >= small[0].indexCount, "large objects keep more detail than small ones");
        check(&selectMeshLod(data.primitives, build.lods, 1.0f, 0.0f, px, 1.5f) == &data.primitives, "zero distance is safe");
        check(&selectMeshLod(data.primitives, {}, 1.0f, 100.0f, px, 1.5f) == &data.primitives, "no levels -> base");
    }
}

int main() {
    try {
        testSimplifiesDenseMesh();
        testSkipsSmallAndSkinned();
        testSmallPrimitiveKeepsLevelAbove();
        testSelection();
        std::cout << "MeshLodTest passed\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "MeshLodTest FAILED: " << e.what() << "\n";
        return 1;
    }
}
