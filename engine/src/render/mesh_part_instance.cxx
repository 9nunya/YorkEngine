#include "engine/render/mesh_part_instance.hxx"

#include <utility>

namespace york::engine {
    MeshPartInstance::MeshPartInstance(render::MeshId mesh, std::string name)
        : BasePart{InstanceType::MeshPart, std::move(name)}, mesh_{mesh} {}

    void MeshPartInstance::setMesh(const render::MeshId mesh) {
        if (mesh_.value == mesh.value)
            return;
        mesh_ = mesh;
        VisualChanged.fire();
    }
}
