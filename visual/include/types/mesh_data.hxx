#ifndef YORK_MESH_DATA_HXX
#define YORK_MESH_DATA_HXX

#include <cstdint>
#include <optional>
#include <memory>
#include <vector>

#include "types/animation_data.hxx"
#include "types/vertex.hxx"

namespace york::types {
    struct MeshLodBuild;
    struct MeshPrimitiveData {
        // Indices address the combined MeshData arrays; the importer rebases local vertex indices
        // as primitives are appended, so every draw uses vertexOffset = 0.
        uint32_t firstIndex{};
        uint32_t indexCount{};
        // Index into the source VisualAssetBundle material collection; rendering can resolve it later.
        std::optional<uint32_t> materialIndex{};
    };

    // CPU-side mesh data, suitable for being populated by an importer without Vulkan dependencies.
    struct MeshData {
        std::vector<Vertex> vertices;
        std::vector<uint32_t> indices;
        std::vector<MeshPrimitiveData> primitives;
        // Empty for a static mesh; otherwise one entry per vertex. Kept out
        // of Vertex so static meshes and the GPU vertex layout are unchanged.
        std::vector<SkinVertex> skin;
        // Shapes a skinned MeshPart can take (MeshPart SetMorphs).
        std::vector<MorphTargetData> morphs;
        // Keep open borders fixed in every LOD level. Needed where meshes tile
        // (terrain chunks: a border that moved would open a crack). Others
        // (scanned props, whose open borders and seams otherwise stop the
        // simplifier dead) may free them when a locked level fails, and get
        // a deeper far level.
        bool lockLodBorders{false};
        // Upload hint for instanced batches that select their own meshes.
        bool generateLods{true};
        // Levels of detail already simplified (on a loader thread), so the upload only copies
        // them. Empty: the upload builds them itself. Must be dropped if generateLods is turned off.
        std::shared_ptr<const MeshLodBuild> lodBuild;
    };
}

#endif // YORK_MESH_DATA_HXX
