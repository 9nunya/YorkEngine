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

namespace york::engine {
    // Event-maintained CPU render snapshot for one World. It owns no Instances
    // or GPU resources; mutations update its cached draw and light arrays.
    class VisualScene {
    public:
        explicit VisualScene(World &world);
        ~VisualScene();

        VisualScene(const VisualScene &) = delete;
        VisualScene &operator=(const VisualScene &) = delete;

        [[nodiscard]] const std::vector<render::RenderItem> &renderItems() const noexcept
            { return renderItems_; }
        [[nodiscard]] const std::vector<types::Light> &lights() const noexcept
            { return lights_; }
        void setPartMesh(Part::Shape shape, render::MeshId mesh);

    private:
        struct TrackedInstance {
            RenderableInstance *renderable{};
            LightInstance *light{};
            Part *part{};
            Event<Instance *>::Connection destroying;
            Event<ClassAttribute, bool>::Connection classAttributeChanged;
            Event<>::Connection visualChanged;
            Event<>::Connection lightChanged;
            Event<Part::Shape, Part::Shape>::Connection partShapeChanged;
            Event<PFrame, PFrame>::Connection worldPFrameChanged;
        };

        void scanExisting();
        void track(Instance &instance);
        void untrack(Instance &instance);
        void applyPartMesh(Instance &instance);
        void refreshRenderableCapability(Instance &instance);
        void refreshRenderable(Instance &instance);
        void refreshLight(Instance &instance);
        void rebuildRenderItems();
        void rebuildLights();

        World &world_;
        std::array<std::optional<render::MeshId>, 4> partMeshes_{};
        Event<Instance *, Instance *>::Connection descendantAddedConnection_;
        Event<Instance *, Instance *>::Connection descendantRemovingConnection_;
        std::unordered_map<Instance *, TrackedInstance> tracked_;
        std::unordered_map<Instance *, render::RenderItem> itemByInstance_;
        std::unordered_map<Instance *, types::Light> lightByInstance_;
        std::vector<Instance *> renderOrder_;
        std::vector<Instance *> lightOrder_;
        std::vector<render::RenderItem> renderItems_;
        std::vector<types::Light> lights_;
    };
}

#endif // YORK_ENGINE_VISUAL_SCENE_HXX
