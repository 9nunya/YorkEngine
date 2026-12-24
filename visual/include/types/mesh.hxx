#ifndef YORK_MESH_HXX
#define YORK_MESH_HXX

#include <optional>
#include <vector>

#include "types/geometry_buffer.hxx"
#include "types/mesh_data.hxx"
#include "types/mesh_lod.hxx"

namespace york::types {
    class Mesh {
    public:
        Mesh(const MeshData &data, render::Device &device,
             uint32_t materialIndexOffset = 0);
        Mesh(const Mesh &) = delete;
        Mesh &operator=(const Mesh &) = delete;
        Mesh(Mesh &&) = delete;
        Mesh &operator=(Mesh &&) = delete;

        [[nodiscard]] inline const GeometryBuffer &geometry() const
            { return geometry_; }
        [[nodiscard]] inline uint32_t indexCount() const
            { return geometry_.indexCount(); }
        [[nodiscard]] inline const std::vector<MeshPrimitiveData> &primitives() const
            { return primitives_; }
        // Coarser levels, finest first; level i+1 is index i. Empty when the
        // mesh is small, skinned, or would not simplify.
        [[nodiscard]] inline const std::vector<MeshLod> &lods() const { return lods_; }
        // A skinned mesh's simpler shadow, one entry per primitive; null without one.
        [[nodiscard]] inline const std::vector<MeshPrimitiveData> *shadowPrimitives() const
            { return shadow_ ? &shadow_->primitives : nullptr; }
        // The primitives to draw for a view. Picks the coarsest level whose
        // simplification error stays under `maxPixelError` on screen for an
        // object `scale` times the mesh's size, `distance` away, where
        // `pxPerUnitAtOne` is viewport pixels spanned by one unit at distance 1.
        [[nodiscard]] const std::vector<MeshPrimitiveData> &primitivesFor(
            float scale, float distance, float pxPerUnitAtOne, float maxPixelError) const;
        [[nodiscard]] inline glm::vec3 boundsMin() const { return boundsMin_; }
        [[nodiscard]] inline glm::vec3 boundsMax() const { return boundsMax_; }

        // For a mesh made before its materials had their place: moves every
        // primitive's material index on by `offset`.
        void offsetMaterials(uint32_t offset);

    private:
        Mesh(MeshLodBuild build, const MeshData &data, render::Device &device, uint32_t materialIndexOffset);

        std::vector<MeshPrimitiveData> primitives_;
        std::vector<MeshLod> lods_;
        std::optional<MeshLod> shadow_;
        glm::vec3 boundsMin_{};
        glm::vec3 boundsMax_{};
        GeometryBuffer geometry_;
    };
}

#endif // YORK_MESH_HXX
