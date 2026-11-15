#ifndef YORK_ENGINE_PRIMITIVE_MESHES_HXX
#define YORK_ENGINE_PRIMITIVE_MESHES_HXX

#include <array>

#include "types/mesh_data.hxx"

namespace york::engine::detail {
    // Order matches Part::Shape: Box, Cylinder, Ball, Capsule.
    [[nodiscard]] std::array<types::MeshData, 4> makePrimitivePartMeshes();
}

#endif // YORK_ENGINE_PRIMITIVE_MESHES_HXX
