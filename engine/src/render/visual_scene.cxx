#include "engine/render/visual_scene.hxx"

#include <algorithm>
#include <stdexcept>

#include "engine/core/positional_instance.hxx"

namespace york::engine {
    namespace {
        size_t partShapeIndex(const Part::Shape shape) {
            switch (shape) {
            case Part::Shape::Box: return 0;
            case Part::Shape::Cylinder: return 1;
            case Part::Shape::Ball: return 2;
            case Part::Shape::Capsule: return 3;
            }
            throw std::invalid_argument("Part shape is not supported");
        }
    }

    VisualScene::VisualScene(World &world) : world_{world} {
        descendantAddedConnection_ = world_.DescendantAdded.connect(
            [this](Instance *, Instance *descendant) {
                if (descendant != nullptr)
                    track(*descendant);
            });
        descendantRemovingConnection_ = world_.DescendantRemoving.connect(
            [this](Instance *, Instance *descendant) {
                if (descendant != nullptr)
                    untrack(*descendant);
            });
        scanExisting();
    }

    VisualScene::~VisualScene() {
        descendantAddedConnection_.disconnect();
        descendantRemovingConnection_.disconnect();
        for (auto &[instance, entry] : tracked_) {
            (void)instance;
            entry.destroying.disconnect();
            entry.classAttributeChanged.disconnect();
            entry.visualChanged.disconnect();
            entry.lightChanged.disconnect();
            entry.partShapeChanged.disconnect();
            entry.worldPFrameChanged.disconnect();
        }
    }

    void VisualScene::setPartMesh(const Part::Shape shape, const render::MeshId mesh) {
        const size_t index = partShapeIndex(shape);
        partMeshes_[index] = mesh;
        for (auto &[instance, entry] : tracked_) {
            (void)instance;
            if (entry.part != nullptr && entry.part->shape() == shape)
                entry.part->setResolvedMesh(mesh);
        }
    }

    void VisualScene::scanExisting() {
        for (Instance *descendant : world_.descendants())
            track(*descendant);
    }

    void VisualScene::track(Instance &instance) {
        const auto [position, inserted] = tracked_.try_emplace(&instance);
        if (!inserted)
            return;

        TrackedInstance &entry = position->second;
        entry.destroying = instance.Destroying.connect([this, ptr = &instance](Instance *) {
            untrack(*ptr);
        });
        entry.classAttributeChanged = instance.ClassAttributeChanged.connect(
            [this, ptr = &instance](const ClassAttribute attribute, bool) {
                if (attribute == ClassAttribute::Renderable)
                    refreshRenderableCapability(*ptr);
            });

        entry.light = dynamic_cast<LightInstance *>(&instance);
        if (entry.light != nullptr) {
            lightOrder_.push_back(&instance);
            lightByInstance_.emplace(&instance, entry.light->worldLight());
            entry.lightChanged = entry.light->LightChanged.connect(
                [this, ptr = &instance] { refreshLight(*ptr); });
        }

        entry.part = dynamic_cast<Part *>(&instance);
        if (entry.part != nullptr) {
            const size_t index = partShapeIndex(entry.part->shape());
            if (partMeshes_[index])
                entry.part->setResolvedMesh(*partMeshes_[index]);
            entry.partShapeChanged = entry.part->ShapeChanged.connect(
                [this, ptr = &instance](Part::Shape, Part::Shape) {
                    applyPartMesh(*ptr);
                });
        }

        if (auto *positional = dynamic_cast<PositionalInstance *>(&instance)) {
            entry.worldPFrameChanged = positional->WorldPFrameChanged.connect(
                [this, ptr = &instance](PFrame, PFrame) {
                    refreshRenderable(*ptr);
                    refreshLight(*ptr);
                });
        }

        refreshRenderableCapability(instance);
        if (entry.light != nullptr)
            rebuildLights();
    }

    void VisualScene::untrack(Instance &instance) {
        const auto found = tracked_.find(&instance);
        if (found == tracked_.end())
            return;
        found->second.destroying.disconnect();
        found->second.classAttributeChanged.disconnect();
        found->second.visualChanged.disconnect();
        found->second.lightChanged.disconnect();
        found->second.partShapeChanged.disconnect();
        found->second.worldPFrameChanged.disconnect();

        const bool removedRenderable = itemByInstance_.erase(&instance) != 0;
        const bool removedLight = lightByInstance_.erase(&instance) != 0;
        tracked_.erase(found);
        if (removedRenderable) {
            std::erase(renderOrder_, &instance);
            rebuildRenderItems();
        }
        if (removedLight) {
            std::erase(lightOrder_, &instance);
            rebuildLights();
        }
    }

    void VisualScene::applyPartMesh(Instance &instance) {
        const auto found = tracked_.find(&instance);
        if (found == tracked_.end() || found->second.part == nullptr)
            return;
        const size_t index = partShapeIndex(found->second.part->shape());
        if (partMeshes_[index])
            found->second.part->setResolvedMesh(*partMeshes_[index]);
    }

    void VisualScene::refreshRenderableCapability(Instance &instance) {
        const auto found = tracked_.find(&instance);
        if (found == tracked_.end())
            return;

        TrackedInstance &entry = found->second;
        auto *renderable = instance.hasClassAttribute(ClassAttribute::Renderable)
            ? dynamic_cast<RenderableInstance *>(&instance)
            : nullptr;
        if (renderable == entry.renderable)
            return;

        if (entry.renderable != nullptr) {
            entry.visualChanged.disconnect();
            itemByInstance_.erase(&instance);
            std::erase(renderOrder_, &instance);
            entry.renderable = nullptr;
        }

        if (renderable != nullptr) {
            entry.renderable = renderable;
            renderOrder_.push_back(&instance);
            itemByInstance_[&instance] = renderable->visualTransform();
            entry.visualChanged = renderable->VisualChanged.connect(
                [this, ptr = &instance] { refreshRenderable(*ptr); });
        }
        rebuildRenderItems();
    }

    void VisualScene::refreshRenderable(Instance &instance) {
        const auto found = tracked_.find(&instance);
        if (found == tracked_.end() || found->second.renderable == nullptr)
            return;
        itemByInstance_[&instance] = found->second.renderable->visualTransform();
        rebuildRenderItems();
    }

    void VisualScene::refreshLight(Instance &instance) {
        const auto found = tracked_.find(&instance);
        if (found == tracked_.end() || found->second.light == nullptr)
            return;
        lightByInstance_[&instance] = found->second.light->worldLight();
        rebuildLights();
    }

    void VisualScene::rebuildRenderItems() {
        renderItems_.clear();
        renderItems_.reserve(renderOrder_.size());
        for (Instance *instance : renderOrder_)
            if (const auto found = itemByInstance_.find(instance);
                found != itemByInstance_.end())
                renderItems_.push_back(found->second);
    }

    void VisualScene::rebuildLights() {
        lights_.clear();
        lights_.reserve(lightOrder_.size());
        for (Instance *instance : lightOrder_)
            if (const auto found = lightByInstance_.find(instance);
                found != lightByInstance_.end())
                lights_.push_back(found->second);
    }
}
