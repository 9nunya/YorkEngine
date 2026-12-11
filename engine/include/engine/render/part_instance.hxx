#ifndef YORK_ENGINE_PART_INSTANCE_HXX
#define YORK_ENGINE_PART_INSTANCE_HXX

#include <cstdint>
#include <string>

#include "engine/render/base_part.hxx"

namespace york::engine {
    class VisualScene;

    class Part : public BasePart {
    public:
        enum class Shape : std::uint8_t {
            Box,
            Cylinder,
            Ball,
            // A capsule runs along local Y. Its size is interpreted as
            // (diameter, cylindrical segment length, diameter); the round caps
            // extend another radius beyond each end of the segment.
            Capsule,
        };

        explicit Part(
            Shape shape = Shape::Box,
            glm::vec3 size = glm::vec3{1.0f},
            std::string name = "Part");

        [[nodiscard]] Shape shape() const noexcept { return shape_; }
        void setShape(Shape shape);
        [[nodiscard]] LocalBounds localBounds() const override;

        Event<Shape, Shape> ShapeChanged;

    protected:
        [[nodiscard]] render::MeshId meshId() const noexcept override { return mesh_; }
        [[nodiscard]] std::vector<physics::Collider> defaultColliders() const override;

    private:
        friend class VisualScene;
        void setResolvedMesh(render::MeshId mesh);

        Shape shape_;
        render::MeshId mesh_{};
    };
}

#endif // YORK_ENGINE_PART_INSTANCE_HXX
