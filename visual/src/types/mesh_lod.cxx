#include "types/mesh_lod.hxx"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>

#include <meshoptimizer.h>

#include "types/vertex.hxx"

namespace york::types {
    MeshLodBuild buildMeshLods(const MeshData &data) {
        MeshLodBuild build;
        build.indices = data.indices;
        if (!data.generateLods || data.vertices.empty())
            return build;
        // Skinned vertices are deformed per frame from weights simplification
        // does not see: what is looked at keeps its full detail, and only the
        // shadow, a silhouette on the ground, is made simpler.
        if (!data.skin.empty()) {
            MeshLod shadow;
            const float *positions = &data.vertices.front().position.x;
            bool reduced = false;
            for (const MeshPrimitiveData &primitive : data.primitives) {
                std::vector<uint32_t> welded(primitive.indexCount), simple(primitive.indexCount);
                meshopt_generateShadowIndexBuffer(welded.data(), data.indices.data() + primitive.firstIndex,
                                                  primitive.indexCount, positions, data.vertices.size(),
                                                  sizeof(glm::vec3), sizeof(Vertex));
                float error = 0.0f;
                simple.resize(meshopt_simplify(simple.data(), welded.data(), welded.size(), positions,
                                               data.vertices.size(), sizeof(Vertex),
                                               std::max<size_t>(primitive.indexCount / 5 / 3 * 3, 300), 0.01f, 0, &error));
                if (simple.size() < 3)
                    simple = std::move(welded);
                meshopt_optimizeVertexCache(simple.data(), simple.data(), simple.size(), data.vertices.size());
                MeshPrimitiveData made = primitive;
                made.firstIndex = static_cast<uint32_t>(build.indices.size());
                made.indexCount = static_cast<uint32_t>(simple.size());
                reduced |= made.indexCount < primitive.indexCount;
                build.indices.insert(build.indices.end(), simple.begin(), simple.end());
                shadow.primitives.push_back(made);
            }
            if (reduced)
                build.shadow = std::move(shadow);
            else
                build.indices = data.indices;
            return build;
        }

        constexpr uint32_t kMinIndices = 360;  // 120 triangles
        struct Step { float ratio; float error; };
        constexpr Step lockedSteps[] = {{0.5f, 0.02f}, {0.25f, 0.05f}, {0.10f, 0.12f}};
        // Free-border meshes also get a far level for small-on-screen props.
        constexpr Step freeSteps[] = {{0.5f, 0.02f}, {0.25f, 0.05f}, {0.10f, 0.12f}, {0.03f, 0.3f}};
        const bool locked = data.lockLodBorders;
        const Step *steps = locked ? lockedSteps : freeSteps;
        const size_t stepCount = locked ? std::size(lockedSteps) : std::size(freeSteps);
        constexpr size_t kStride = sizeof(Vertex);
        const float *positions = &data.vertices.front().position.x;
        const float *attributes = &data.vertices.front().normal.x;  // normal xyz, uv
        const float attributeWeights[5] = {0.4f, 0.4f, 0.4f, 0.6f, 0.6f};
        const float scale = meshopt_simplifyScale(positions, data.vertices.size(), kStride);

        // Where each primitive's current-level indices live, starting at LOD 0.
        std::vector<std::pair<uint32_t, uint32_t>> source;
        for (const auto &primitive : data.primitives)
            source.emplace_back(primitive.firstIndex, primitive.indexCount);

        for (size_t stepIndex = 0; stepIndex < stepCount; ++stepIndex) {
            const Step &step = steps[stepIndex];
            MeshLod lod;
            lod.primitives.reserve(data.primitives.size());
            bool reduced = false;
            std::vector<uint32_t> scratch;
            for (size_t p = 0; p < data.primitives.size(); ++p) {
                MeshPrimitiveData primitive = data.primitives[p];
                const auto [first, count] = source[p];
                const uint32_t original = data.primitives[p].indexCount;
                if (original >= kMinIndices) {
                    const size_t target = std::max<size_t>(
                        static_cast<size_t>(static_cast<float>(original) * step.ratio) / 3 * 3, 3);
                    scratch.resize(count);
                    float relativeError = 0.0f;
                    size_t produced = meshopt_simplifyWithAttributes(
                        scratch.data(), build.indices.data() + first, count, positions, data.vertices.size(),
                        kStride, attributes, kStride, attributeWeights, 5, nullptr, target, step.error,
                        meshopt_SimplifyLockBorder, &relativeError);
                    const auto saving = [&](size_t n) { return n >= 3 && n * 10 <= static_cast<size_t>(count) * 9; };
                    if (!locked && !saving(produced)) {
                        // Open borders / seams blocked it: free the borders.
                        produced = meshopt_simplifyWithAttributes(
                            scratch.data(), build.indices.data() + first, count, positions, data.vertices.size(),
                            kStride, attributes, kStride, attributeWeights, 5, nullptr, target, step.error,
                            0, &relativeError);
                        // Far levels only: ignore topology entirely.
                        if (!saving(produced) && step.ratio <= 0.25f)
                            produced = meshopt_simplifySloppy(
                                scratch.data(), build.indices.data() + first, count, positions,
                                data.vertices.size(), kStride, target, step.error, &relativeError);
                    }
                    // Keep the level only if it is a real saving.
                    if (produced >= 3 && produced * 10 <= static_cast<size_t>(count) * 9) {
                        primitive.firstIndex = static_cast<uint32_t>(build.indices.size());
                        primitive.indexCount = static_cast<uint32_t>(produced);
                        build.indices.insert(build.indices.end(), scratch.begin(), scratch.begin() + produced);
                        source[p] = {primitive.firstIndex, primitive.indexCount};
                        lod.error = std::max(lod.error, relativeError * scale);
                        reduced = true;
                        lod.primitives.push_back(primitive);
                        continue;
                    }
                }
                // Too small or would not simplify: this primitive keeps the
                // level above's indices.
                primitive.firstIndex = first;
                primitive.indexCount = count;
                lod.primitives.push_back(primitive);
            }
            if (!reduced)
                break;  // coarser levels would not simplify either
            build.lods.push_back(std::move(lod));
        }
        return build;
    }

    const std::vector<MeshPrimitiveData> &selectMeshLod(
        const std::vector<MeshPrimitiveData> &base, const std::vector<MeshLod> &lods,
        const float scale, const float distance, const float pxPerUnitAtOne, const float maxPixelError) {
        if (lods.empty() || !(distance > 0.0f) || !std::isfinite(distance))
            return base;
        const float pixelsPerError = std::max(scale, 0.0f) * pxPerUnitAtOne / distance;
        const std::vector<MeshPrimitiveData> *chosen = &base;
        for (const MeshLod &lod : lods) {
            if (lod.error * pixelsPerError > maxPixelError)
                break;
            chosen = &lod.primitives;
        }
        return *chosen;
    }
}
