#ifndef YORK_ENGINE_RENDERABLE_INSTANCE_HXX
#define YORK_ENGINE_RENDERABLE_INSTANCE_HXX

#include "engine/core/event.hxx"
#include "render/render_frame.hxx"

namespace york::engine {
    class Instance;

    // Rendering capability shared by Instance subclasses. It is an interface,
    // not a second owner or a second place to store scene membership.
    class RenderableInstance {
    public:
        virtual ~RenderableInstance() = default;
        [[nodiscard]] virtual render::RenderItem visualTransform() const = 0;
        [[nodiscard]] virtual Instance &instance() noexcept = 0;

        Event<> VisualChanged;
    };
}

#endif // YORK_ENGINE_RENDERABLE_INSTANCE_HXX
