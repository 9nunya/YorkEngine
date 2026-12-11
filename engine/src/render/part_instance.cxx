#include "engine/render/part_instance.hxx"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace york::engine {
    namespace {
        bool isValidShape(const Part::Shape shape) {
            switch (shape) {
            case Part::Shape::Box:
            case Part::Shape::Cylinder:
            case Part::Shape::Ball:
            case Part::Shape::Capsule:
                return true;
            }
            return false;
        }
    }

    Part::Part(const Shape shape, const glm::vec3 size, std::string name)
        : BasePart{InstanceType::Part, std::move(name)}, shape_{shape} {
        if (!isValidShape(shape_))
            throw std::invalid_argument("Part shape is not supported");
        setSize(size);
    }

    LocalBounds Part::localBounds() const {
        LocalBounds bounds = BasePart::localBounds();
        // The round caps reach a radius past each end of the segment.
        if (shape_ == Shape::Capsule) {
            const float radius = 0.5f * std::max(size().x, size().z);
            bounds.min.y -= radius;
            bounds.max.y += radius;
        }
        return bounds;
    }

    std::vector<physics::Collider> Part::defaultColliders() const {
        if (shape_ == Shape::Ball) {
            // A sphere enclosing the scaled visual ball also handles nonuniform size.
            return {physics::Collider{.geometry = physics::Shapes::Sphere{
                0.5f * std::max({size().x, size().y, size().z})}}};
        }
        if (shape_ == Shape::Capsule) {
            // The mesh uses a circular cross-section. A nonuniform X/Z scale
            // cannot be represented by a capsule collider, so fit the smaller
            // diameter rather than allowing the collider to exceed the visual.
            return {physics::Collider{.geometry = physics::Shapes::Capsule{
                0.5f * std::min(size().x, size().z), size().y}}};
        }
        // A cylinder uses its enclosing box unless the caller supplies a collider.
        return BasePart::defaultColliders();
    }

    void Part::setShape(const Shape shape) {
        if (!isValidShape(shape))
            throw std::invalid_argument("Part shape is not supported");
        if (shape_ == shape)
            return;

        const Shape oldShape = shape_;
        shape_ = shape;
        ShapeChanged.fire(shape_, oldShape);
        defaultCollidersChanged();
        VisualChanged.fire();
    }

    void Part::setResolvedMesh(const render::MeshId mesh) {
        if (mesh_.value == mesh.value)
            return;
        mesh_ = mesh;
        VisualChanged.fire();
    }
}
