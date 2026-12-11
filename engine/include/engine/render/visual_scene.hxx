#ifndef YORK_ENGINE_VISUAL_SCENE_HXX
#define YORK_ENGINE_VISUAL_SCENE_HXX

#include <array>
#include <optional>
#include <unordered_map>
#include <vector>

#include "engine/core/world/world.hxx"
#include "engine/render/light_instance.hxx"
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
            if (renderItemsDirty_) buildRenderItems();
            return renderItems_;
        }
        [[nodiscard]] const std::vector<types::Light> &lights() const noexcept {
            if (lightsDirty_) buildLights();
            return lights_;
        }
        // Enabled Vignettes in the World, in the order they were added.
        [[nodiscard]] const std::vector<render::ScreenVignette> &vignettes() const noexcept
            { return vignettes_; }
        void setPartMesh(Part::Shape shape, render::MeshId mesh);

    private:
        struct TrackedInstance {
            RenderableInstance *renderable{};
            LightInstance *light{};
            VignetteInstance *vignette{};
            Part *part{};
            Event<Instance *>::Connection destroying;
            Event<ClassAttribute, bool>::Connection classAttributeChanged;
            Event<>::Connection visualChanged;
            Event<>::Connection lightChanged;
            Event<>::Connection vignetteChanged;
            Event<Part::Shape, Part::Shape>::Connection partShapeChanged;
            Event<PFrame, PFrame>::Connection worldPFrameChanged;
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
        void rebuildRenderItems() noexcept { renderItemsDirty_ = true; }
        void rebuildLights() noexcept { lightsDirty_ = true; }
        void buildRenderItems() const;
        void buildLights() const;
        void rebuildVignettes();

        World &world_;
        std::array<std::optional<render::MeshId>, 4> partMeshes_{};
        Event<Instance *, Instance *>::Connection descendantAddedConnection_;
        Event<Instance *, Instance *>::Connection descendantRemovingConnection_;
        std::unordered_map<Instance *, TrackedInstance> tracked_;
        std::unordered_map<Instance *, render::RenderItem> itemByInstance_;
        std::unordered_map<Instance *, types::Light> lightByInstance_;
        std::vector<Instance *> renderOrder_;
        std::vector<Instance *> lightOrder_;
        mutable std::vector<render::RenderItem> renderItems_;
        mutable std::vector<types::Light> lights_;
        mutable bool renderItemsDirty_{true};
        mutable bool lightsDirty_{true};
        std::vector<Instance *> vignetteOrder_;
        std::vector<render::ScreenVignette> vignettes_;
    };
}

#endif // YORK_ENGINE_VISUAL_SCENE_HXX
