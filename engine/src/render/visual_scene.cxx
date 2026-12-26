#include "engine/render/visual_scene.hxx"

#include <algorithm>
#include <cstdlib>
#include <stdexcept>
#include <utility>

#include "engine/core/positional_instance.hxx"
#include "engine/render/base_part.hxx"
#include "engine/render/material_library.hxx"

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
            entry.stainsPending.disconnect();
            entry.physicsChanged.disconnect();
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

    bool VisualScene::usePersistentPackets() noexcept {
        static const bool enabled = [] {
            const auto *flag = std::getenv("YORK_FRAME_PACKET_CACHE");
            return flag && flag[0] == '1' && flag[1] == '\0';
        }();
        return enabled;
    }

    void VisualScene::copyRenderItems(std::vector<render::RenderItem> &out, std::uint64_t &revision) const {
        const auto &source = renderItems();
        if (!usePersistentPackets() || revision != packetRevision_ || out.size() < source.size()) {
            out.assign(source.begin(), source.end());
            revision = packetRevision_;
            return;
        }
        out.resize(source.size());
        for (std::size_t slot : liveDrawSlots_)
            out[slot] = source[slot];
    }

    void VisualScene::takeStains(const std::span<render::RenderItem> items, std::vector<render::StainImpact> &store) {
        store.clear();
        if (stained_.empty())
            return;
        std::unordered_map<uint64_t, std::size_t> bySurface;
        for (std::size_t index = 0; index < items.size(); ++index)
            if (items[index].stainSurface != 0)
                bySurface.emplace(items[index].stainSurface, index);
        struct Taken {
            std::size_t item, first, count;
        };
        std::vector<Taken> taken;
        std::erase_if(stained_, [&](MeshPartInstance *part) {
            const auto found = bySurface.find(part->stainSurface());
            if (found == bySurface.end() || !items[found->second].visible)
                return false;
            const std::size_t first = store.size();
            items[found->second].stainClear = part->takeStains(store);
            taken.push_back({found->second, first, store.size() - first});
            return true;
        });
        // Spans only once the store has stopped growing.
        for (const Taken &t : taken)
            items[t.item].stainImpacts = std::span<const render::StainImpact>{store.data() + t.first, t.count};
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

        entry.vignette = dynamic_cast<VignetteInstance *>(&instance);
        if (entry.vignette != nullptr) {
            vignetteOrder_.push_back(&instance);
            entry.vignetteChanged = entry.vignette->VignetteChanged.connect([this] { rebuildVignettes(); });
            rebuildVignettes();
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

        entry.meshPart = dynamic_cast<MeshPartInstance *>(&instance);
        if (entry.meshPart != nullptr) {
            const auto queue = [this, part = entry.meshPart] {
                if (std::ranges::find(stained_, part) == stained_.end())
                    stained_.push_back(part);
            };
            entry.stainsPending = entry.meshPart->StainsPending.connect(queue);
            // Stained before it entered the World.
            if (!entry.meshPart->pendingStains().empty() || entry.meshPart->stainClearPending())
                queue();
        }

        // Body-mode changes use PhysicsChanged, not VisualChanged. Subscribe
        // only for typed draw packets and ignore physics edits that do not
        // change whether this instance belongs to the static cohort.
        if (auto *part = entry.part != nullptr ? static_cast<BasePart *>(entry.part)
                                              : static_cast<BasePart *>(entry.meshPart)) {
            entry.physicsChanged = part->PhysicsChanged.connect(
                [this, part, rigid = (part->bodyMode() == physics::BodyMode::Static)]() mutable {
                    const bool nowRigid = part->bodyMode() == physics::BodyMode::Static;
                    if (nowRigid == rigid)
                        return;
                    rigid = nowRigid;
                    refreshRenderable(*part);
                });
        }

        if (auto *positional = dynamic_cast<PositionalInstance *>(&instance)) {
            entry.worldPFrameChanged = positional->WorldPFrameChanged.connect(
                [this, ptr = &instance, tracked = &entry](PFrame, PFrame) {
                    if (tracked->moved || (tracked->renderable == nullptr && tracked->light == nullptr))
                        return;
                    tracked->moved = true;
                    moved_.push_back(ptr);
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
        found->second.vignetteChanged.disconnect();
        found->second.partShapeChanged.disconnect();
        found->second.worldPFrameChanged.disconnect();
        found->second.stainsPending.disconnect();
        found->second.physicsChanged.disconnect();
        if (found->second.meshPart != nullptr)
            std::erase(stained_, found->second.meshPart);

        if (found->second.moved)
            std::erase(moved_, &instance);

        const bool removedRenderable = itemByInstance_.erase(&instance) != 0;
        const bool removedLight = lightByInstance_.erase(&instance) != 0;
        const bool removedVignette = found->second.vignette != nullptr;
        tracked_.erase(found);
        if (removedVignette) {
            std::erase(vignetteOrder_, &instance);
            rebuildVignettes();
        }
        if (removedRenderable) {
            ++spatialRevision_;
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

    void VisualScene::resolveMaterialName(Instance &instance) const {
        auto *part = dynamic_cast<BasePart *>(&instance);
        if (part == nullptr || part->materialName().empty() || part->materialOverride())
            return;
        const MaterialLibrary *library = world_.materialLibrary();
        if (library == nullptr)
            return;  // no renderer yet (headless): the name stays for later
        if (const auto id = library->id(part->materialName()))
            part->bindMaterialId(*id);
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
        ++spatialRevision_;

        if (entry.renderable != nullptr) {
            entry.visualChanged.disconnect();
            itemByInstance_.erase(&instance);
            std::erase(renderOrder_, &instance);
            entry.renderable = nullptr;
        }

        if (renderable != nullptr) {
            entry.renderable = renderable;
            renderOrder_.push_back(&instance);
            resolveMaterialName(instance);
            itemByInstance_[&instance] = renderable->visualTransform();
            itemByInstance_[&instance].motionKey = reinterpret_cast<std::uintptr_t>(&instance);
            // Skin and stain residency emit VisualChanged and move a mesh
            // out of the cached cohort before the next snapshot.
            itemByInstance_[&instance].stableSpatialBounds =
                (entry.part && entry.part->bodyMode() == physics::BodyMode::Static) ||
                (entry.meshPart && entry.meshPart->bodyMode() == physics::BodyMode::Static &&
                 !entry.meshPart->skin() && entry.meshPart->stainSurface() == 0);
            entry.visualChanged = renderable->VisualChanged.connect(
                [this, ptr = &instance] { refreshRenderable(*ptr); });
        }
        rebuildRenderItems();
    }

    void VisualScene::refreshRenderable(Instance &instance) {
        const auto found = tracked_.find(&instance);
        if (found == tracked_.end() || found->second.renderable == nullptr)
            return;
        resolveMaterialName(instance);
        auto next = found->second.renderable->visualTransform();
        const auto &entry = found->second;
        next.motionKey = reinterpret_cast<std::uintptr_t>(&instance);
        next.stableSpatialBounds = (entry.part && entry.part->bodyMode() == physics::BodyMode::Static) ||
            (entry.meshPart && entry.meshPart->bodyMode() == physics::BodyMode::Static &&
             !entry.meshPart->skin() && entry.meshPart->stainSurface() == 0);
        auto &old = itemByInstance_[&instance];
        const bool membershipChanged = !entry.part && (next.mesh.value == 0) != (old.mesh.value == 0);
        const bool cohortChanged = next.stableSpatialBounds != old.stableSpatialBounds;
        const bool spatialChanged = next.stableSpatialBounds &&
            (next.mesh != old.mesh || next.worldTransform != old.worldTransform ||
             next.visible != old.visible || next.materialOverride != old.materialOverride);
        if (cohortChanged || membershipChanged || spatialChanged)
            ++spatialRevision_;
        // Color and roughness change the stable packet, but not its bounds.
        if (spatialChanged || (next.stableSpatialBounds &&
            (next.color != old.color || next.roughnessOverride != old.roughnessOverride)))
            ++packetRevision_;
        old = next;
        if (!usePersistentPackets() || cohortChanged || membershipChanged) {
            rebuildRenderItems();
        } else if (!renderItemsDirty_ && entry.drawSlot < renderItems_.size()) {
            renderItems_[entry.drawSlot] = next;
        }
    }

    void VisualScene::refreshMoved() {
        // Naming a material can fire back into here; nothing it does moves a part.
        const std::vector<Instance *> moved = std::exchange(moved_, {});
        for (Instance *instance : moved) tracked_.at(instance).moved = false;
        for (Instance *instance : moved) {
            refreshRenderable(*instance);
            refreshLight(*instance);
        }
    }

    void VisualScene::refreshLight(Instance &instance) {
        const auto found = tracked_.find(&instance);
        if (found == tracked_.end() || found->second.light == nullptr)
            return;
        lightByInstance_[&instance] = found->second.light->worldLight();
        rebuildLights();
    }

    void VisualScene::buildRenderItems() const {
        renderItemsDirty_ = false;
        renderItems_.clear();
        liveDrawSlots_.clear();
        renderItems_.reserve(renderOrder_.size());
        for (Instance *instance : renderOrder_) {
            const auto found = itemByInstance_.find(instance);
            if (found == itemByInstance_.end())
                continue;
            // For an asset-backed MeshPart, MeshId 0 means "no mesh yet" (the
            // asset is missing, or it was inserted in the editor before import)
            // and must not be drawn. A primitive Part resolves its mesh from
            // the scene's shared part meshes, which are unset in headless
            // contexts, so it is kept regardless of MeshId.
            const auto tracked = tracked_.find(instance);
            const bool isPart = tracked != tracked_.end() && tracked->second.part != nullptr;
            if (tracked != tracked_.end())
                tracked->second.drawSlot = static_cast<std::size_t>(-1);
            if (!isPart && found->second.mesh.value == 0)
                continue;
            const auto slot = renderItems_.size();
            if (tracked != tracked_.end())
                tracked->second.drawSlot = slot;
            if (!found->second.stableSpatialBounds)
                liveDrawSlots_.push_back(slot);
            renderItems_.push_back(found->second);
        }
    }

    void VisualScene::buildLights() const {
        lightsDirty_ = false;
        lights_.clear();
        lights_.reserve(lightOrder_.size());
        for (Instance *instance : lightOrder_)
            if (const auto found = lightByInstance_.find(instance);
                found != lightByInstance_.end())
                lights_.push_back(found->second);
    }

    void VisualScene::rebuildVignettes() {
        vignettes_.clear();
        for (Instance *instance : vignetteOrder_) {
            const auto found = tracked_.find(instance);
            if (found == tracked_.end() || found->second.vignette == nullptr) continue;
            if (found->second.vignette->enabled())
                vignettes_.push_back(found->second.vignette->vignette());
        }
    }
}
