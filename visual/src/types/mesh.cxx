#include "types/mesh.hxx"

#include <limits>
#include <stdexcept>


namespace york::types {
    namespace {
        std::vector<MeshPrimitiveData> validatedPrimitives(
            const MeshData &data, const uint32_t materialIndexOffset) {
            if (data.primitives.empty())
                throw std::invalid_argument("a mesh must contain at least one primitive");

            for (const auto &primitive : data.primitives) {
                const uint64_t endIndex = static_cast<uint64_t>(primitive.firstIndex) + primitive.indexCount;
                if (primitive.indexCount == 0 || endIndex > data.indices.size())
                    throw std::invalid_argument("mesh primitive index range is invalid");
            }
            auto primitives = data.primitives;
            for (auto &primitive : primitives)
                if (primitive.materialIndex) {
                    if (*primitive.materialIndex > std::numeric_limits<uint32_t>::max() - materialIndexOffset)
                        throw std::length_error("mesh material index exceeds the scene material range");
                    *primitive.materialIndex += materialIndexOffset;
                }
            return primitives;
        }
    }

    Mesh::Mesh(const MeshData &data, render::Device &device,
               const uint32_t materialIndexOffset)
        : Mesh{data.lodBuild ? MeshLodBuild{*data.lodBuild} : buildMeshLods(data), data, device, materialIndexOffset} {}

    Mesh::Mesh(MeshLodBuild build, const MeshData &data, render::Device &device,
               const uint32_t materialIndexOffset)
        : primitives_{validatedPrimitives(data, materialIndexOffset)},
          lods_{std::move(build.lods)},
          shadow_{std::move(build.shadow)},
          geometry_{data.vertices, build.indices, device} {
        // LOD primitives were copied from the unshifted data; apply the same
        // material offset LOD 0 got.
        for (MeshLod &lod : lods_)
            for (size_t i = 0; i < lod.primitives.size(); ++i)
                lod.primitives[i].materialIndex = primitives_[i].materialIndex;
        if (!data.vertices.empty()) {
            boundsMin_ = boundsMax_ = data.vertices.front().position;
            for (const Vertex &vertex : data.vertices) {
                boundsMin_ = glm::min(boundsMin_, vertex.position);
                boundsMax_ = glm::max(boundsMax_, vertex.position);
            }
        }
    }

    void Mesh::offsetMaterials(const uint32_t offset) {
        const auto move = [offset](std::vector<MeshPrimitiveData> &primitives) {
            for (auto &primitive : primitives)
                if (primitive.materialIndex) {
                    if (*primitive.materialIndex > std::numeric_limits<uint32_t>::max() - offset)
                        throw std::length_error("mesh material index exceeds the scene material range");
                    *primitive.materialIndex += offset;
                }
        };
        move(primitives_);
        for (MeshLod &lod : lods_)
            move(lod.primitives);
    }

    const std::vector<MeshPrimitiveData> &Mesh::primitivesFor(
        const float scale, const float distance, const float pxPerUnitAtOne, const float maxPixelError) const {
        return selectMeshLod(primitives_, lods_, scale, distance, pxPerUnitAtOne, maxPixelError);
    }
}
