#ifndef YORK_MESH_LOD_HXX
#define YORK_MESH_LOD_HXX

#include <cstdint>
#include <optional>
#include <vector>

#include "types/mesh_data.hxx"

namespace york::types {
    // One coarser version of a mesh. It draws from the mesh's own vertex
    // buffer (simplification only drops triangles and re-points indices), so a
    // level costs just its index ranges, appended to the shared index buffer.
    struct MeshLod {
        // Worst-case distance, in the mesh's own units, any surface moved by
        // this simplification. Scaled by the object's size and divided by
        // distance it becomes the on-screen error.
        float error{};
        // One entry per LOD-0 primitive, same order and materials.
        std::vector<MeshPrimitiveData> primitives;
    };

    // Everything Mesh builds from MeshData before any GPU work: the index
    // array with LOD index ranges appended, and the levels that address them.
    struct MeshLodBuild {
        std::vector<uint32_t> indices;
        std::vector<MeshLod> lods;  // coarser levels; empty if none were worth making
        // A skinned mesh's shadow: about a fifth of the triangles, over the
        // same vertices. Seams are welded, so only for surfaces without holes.
        std::optional<MeshLod> shadow;
    };

    // Simplifies each primitive with meshoptimizer into up to three coarser
    // levels (about 1/2, 1/4, 1/10 of the triangles), keeping borders, normals
    // and UVs. Skinned meshes and primitives under ~120 triangles get no
    // levels. Pure CPU; exposed for tests.
    [[nodiscard]] MeshLodBuild buildMeshLods(const MeshData &data);

    // The primitives to draw: the coarsest level in `lods` whose
    // simplification error stays under `maxPixelError` on screen, else `base`.
    // `scale` is the object's size relative to the mesh, `distance` metres to
    // it, and `pxPerUnitAtOne` the viewport pixels one unit spans at distance 1.
    [[nodiscard]] const std::vector<MeshPrimitiveData> &selectMeshLod(
        const std::vector<MeshPrimitiveData> &base, const std::vector<MeshLod> &lods,
        float scale, float distance, float pxPerUnitAtOne, float maxPixelError);
}

#endif // YORK_MESH_LOD_HXX
