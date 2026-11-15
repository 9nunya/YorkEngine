#ifndef YORK_ENGINE_MESH_PART_INSTANCE_HXX
#define YORK_ENGINE_MESH_PART_INSTANCE_HXX

#include <string>

#include "engine/render/base_part.hxx"

namespace york::engine {
    class MeshPartInstance : public BasePart {
    public:
        explicit MeshPartInstance(render::MeshId mesh, std::string name = {});

        [[nodiscard]] render::MeshId mesh() const noexcept { return mesh_; }
        void setMesh(render::MeshId mesh);

    protected:
        [[nodiscard]] render::MeshId meshId() const noexcept override { return mesh_; }

    private:
        render::MeshId mesh_;
    };
}

#endif // YORK_ENGINE_MESH_PART_INSTANCE_HXX
