#ifndef YORK_RENDER_FRAME_HXX
#define YORK_RENDER_FRAME_HXX

#include <optional>
#include <span>

#include <glm/glm.hpp>

#include "render/resource_id.hxx"
#include "types/light.hxx"

namespace york::render {
    // Borrowed, CPU-only description of one image to render. Its spans must
    // remain valid until VisualEngine::renderFrame returns.
    struct RenderItem {
        MeshId mesh;
        glm::mat4 worldTransform{1.0f};
        std::optional<MaterialId> materialOverride;
        bool visible{true};
        // Tint multiplied into the material's base color.
        glm::vec4 color{1.0f};
    };

    struct RenderCamera {
        glm::mat4 view{1.0f};
        glm::mat4 projection{1.0f};
    };

    struct RenderFrame {
        RenderCamera camera;
        glm::vec3 ambientColor{0.08f, 0.08f, 0.08f};
        std::span<const RenderItem> items;
        // Alpha blended items should be supplied back-to-front. Opaque and
        // masked materials are depth tested and can be in any order.
        std::span<const types::Light> lights;
    };
}

#endif // YORK_RENDER_FRAME_HXX
