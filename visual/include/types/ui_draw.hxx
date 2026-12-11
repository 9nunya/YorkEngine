#ifndef YORK_UI_DRAW_HXX
#define YORK_UI_DRAW_HXX

#include <cstddef>
#include <cstdint>
#include <vector>

#include <glm/glm.hpp>

namespace york::types {
    // What the 2D overlay pass draws, built on the CPU by the engine's UI
    // layer. Positions are in UI pixels (top-left origin, +Y down); `scale` is
    // framebuffer pixels per UI pixel.
    //
    // Every primitive is a quad. `shape` carries the quad's position relative
    // to the centre of the element it belongs to and that element's half size,
    // which the fragment shader turns into a rounded-rectangle distance.
    struct UiVertex {
        glm::vec2 position;
        glm::vec2 uv;
        // Linear RGB with straight alpha.
        glm::vec4 color;
        // xy = offset from the element centre, zw = element half size.
        glm::vec4 shape;
        // x = corner radius, y = stroke width, z = mode (UiMode), w = unused.
        glm::vec4 params;
    };

    static_assert(sizeof(UiVertex) == 64);
    static_assert(offsetof(UiVertex, uv) == 8);
    static_assert(offsetof(UiVertex, color) == 16);
    static_assert(offsetof(UiVertex, shape) == 32);
    static_assert(offsetof(UiVertex, params) == 48);

    // Values of UiVertex::params.z; ui.frag switches on them.
    namespace UiMode {
        inline constexpr float Fill = 0.0f;
        inline constexpr float Glyph = 1.0f;
        inline constexpr float Stroke = 2.0f;
    }

    // Texture id 0 is the built-in white texture.
    struct UiBatch {
        std::uint32_t firstIndex{};
        std::uint32_t indexCount{};
        std::uint32_t texture{};
        // Scissor in framebuffer pixels.
        std::int32_t x{};
        std::int32_t y{};
        std::uint32_t width{};
        std::uint32_t height{};
    };

    // A texture the renderer has to create (or replace, for a known id).
    struct UiTextureUpload {
        std::uint32_t id{};
        std::uint32_t width{};
        std::uint32_t height{};
        // sRGB-encoded colour (images) or linear data (glyph coverage in alpha).
        bool srgb{};
        std::vector<std::uint8_t> rgbaPixels;
    };

    struct UiDrawData {
        glm::vec2 surfaceSize{};
        float scale{1.0f};
        std::vector<UiVertex> vertices;
        std::vector<std::uint32_t> indices;
        std::vector<UiBatch> batches;
        // Applied before drawing, in order.
        std::vector<UiTextureUpload> uploads;
        std::vector<std::uint32_t> releases;

        [[nodiscard]] bool empty() const noexcept { return batches.empty(); }
    };
}

#endif // YORK_UI_DRAW_HXX
