#ifndef YORK_ENGINE_VISUAL_SCENE_HXX
#define YORK_ENGINE_VISUAL_SCENE_HXX

#include <array>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "engine/core/world/world.hxx"
#include "engine/render/light_instance.hxx"
#include "engine/render/mesh_part_instance.hxx"
#include "engine/render/part_instance.hxx"
#include "engine/render/renderable_instance.hxx"
#include "engine/render/vignette_instance.hxx"

namespace york::engine {
    // Event-maintained CPU render snapshot for one World. It owns no Instances
    // or GPU resources; mutations update its cached draw and light arrays.
    class VisualScene {
    public:
        explicit VisualScene(World &world);
        ~VisualScene();

        VisualScene(const VisualScene &) = delete;
        VisualScene &operator=(const VisualScene &) = delete;

        // Rebuilt on demand: bodies move every physics tick, and rebuilding the
        // whole list for each one that moved made a tick quadratic in parts.
        [[nodiscard]] const std::vector<render::RenderItem> &renderItems() const noexcept {
            settleMoved();
            if (renderItemsDirty_) buildRenderItems();
            return renderItems_;
        }
        [[nodiscard]] std::uint64_t spatialRevision() const noexcept { settleMoved(); return spatialRevision_; }
        [[nodiscard]] std::uint64_t packetRevision() const noexcept { settleMoved(); return packetRevision_; }
        [[nodiscard]] const std::vector<std::size_t> &liveDrawSlots() const noexcept {
            settleMoved();
            if (renderItemsDirty_) buildRenderItems();
            return liveDrawSlots_;
        }
        static bool usePersistentPackets() noexcept;
        // Keeps an owned, ordered copy. The destination may have frame-only
        // terrain from its last use; trim it and refresh only live slots.
        void copyRenderItems(std::vector<render::RenderItem> &out, std::uint64_t &revision) const;
        [[nodiscard]] const std::vector<types::Light> &lights() const noexcept {
            settleMoved();
            if (lightsDirty_) buildLights();
            return lights_;
        }
        // Enabled Vignettes in the World, in the order they were added.
        [[nodiscard]] const std::vector<render::ScreenVignette> &vignettes() const noexcept
            { return vignettes_; }
        void setPartMesh(Part::Shape shape, render::MeshId mesh);
        // Attaches the stains MeshParts queued since the last frame to their
        // items in `items` (matched by stainSurface), copying the impacts into
        // `store` (cleared first) and pointing each item's stainImpacts there.
        // A part whose item is missing or invisible keeps its stains queued.
        void takeStains(std::span<render::RenderItem> items, std::vector<render::StainImpact> &store);

    private:
        struct TrackedInstance {
            RenderableInstance *renderable{};
            LightInstance *light{};
            VignetteInstance *vignette{};
            Part *part{};
            MeshPartInstance *meshPart{};
            bool moved{false}; // in `moved_`
            mutable std::size_t drawSlot{static_cast<std::size_t>(-1)};
            Event<Instance *>::Connection destroying;
            Event<ClassAttribute, bool>::Connection classAttributeChanged;
            Event<>::Connection visualChanged;
            Event<>::Connection lightChanged;
            Event<>::Connection vignetteChanged;
            Event<Part::Shape, Part::Shape>::Connection partShapeChanged;
            Event<PFrame, PFrame>::Connection worldPFrameChanged;
            Event<>::Connection stainsPending;
            Event<>::Connection physicsChanged;
        };

        void scanExisting();
        void track(Instance &instance);
        void untrack(Instance &instance);
        void applyPartMesh(Instance &instance);
        // Looks a part's named material up in the World's library (loading a
        // photographic one on first use) and records the id on the part.
        void resolveMaterialName(Instance &instance) const;
        void refreshRenderableCapability(Instance &instance);
        void refreshRenderable(Instance &instance);
        void refreshLight(Instance &instance);
        // Mark the lists stale; build* make them again when next read.
        void rebuildRenderItems() noexcept { renderItemsDirty_ = true; ++packetRevision_; }
        void rebuildLights() noexcept { lightsDirty_ = true; }
        void buildRenderItems() const;
        void buildLights() const;
        // Brings what moved since the last look up to date. A body moves every physics
        // tick, but only where it is when a frame is drawn matters here.
        void settleMoved() const {
            if (!moved_.empty()) const_cast<VisualScene *>(this)->refreshMoved();
        }
        void refreshMoved();
        void rebuildVignettes();

        World &world_;
        std::array<std::optional<render::MeshId>, 4> partMeshes_{};
        Event<Instance *, Instance *>::Connection descendantAddedConnection_;
        Event<Instance *, Instance *>::Connection descendantRemovingConnection_;
        std::unordered_map<Instance *, TrackedInstance> tracked_;
        std::unordered_map<Instance *, render::RenderItem> itemByInstance_;
        std::unordered_map<Instance *, types::Light> lightByInstance_;
        std::vector<Instance *> moved_;
        std::vector<Instance *> renderOrder_;
        std::vector<Instance *> lightOrder_;
        mutable std::vector<render::RenderItem> renderItems_;
        mutable std::vector<types::Light> lights_;
        mutable bool renderItemsDirty_{true};
        mutable std::vector<std::size_t> liveDrawSlots_;
        std::uint64_t packetRevision_{1};
        std::uint64_t spatialRevision_{1};
        mutable bool lightsDirty_{true};
        // MeshParts with stains queued for the next frame.
        std::vector<MeshPartInstance *> stained_;
        std::vector<Instance *> vignetteOrder_;
        std::vector<render::ScreenVignette> vignettes_;
    };
}

#endif // YORK_ENGINE_VISUAL_SCENE_HXX
