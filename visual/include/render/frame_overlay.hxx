#ifndef YORK_FRAME_OVERLAY_HXX
#define YORK_FRAME_OVERLAY_HXX

#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

#include "render/vulkan_prelude.hxx"

namespace york::render {
    // The offscreen image the scene was drawn into this frame. It stays in
    // SHADER_READ_ONLY_OPTIMAL for the whole overlay pass, so the overlay can
    // sample it directly (the editor draws it as an ImGui image).
    struct ViewportImage {
        vk::ImageView view;
        vk::Sampler sampler;
        vk::Extent2D extent;
        // Bumped every time the target behind `view` is rebuilt. Handles are
        // recycled by the driver, so a UI that caches one descriptor per image
        // has to key it on this, not on the view handle.
        uint64_t generation{};
    };

    struct OverlayContext {
        uint32_t frameIndex{};
        vk::Extent2D windowExtent;
        // Empty when the viewport has no area this frame (collapsed panel).
        std::optional<ViewportImage> viewport;
    };

    // Recorded inside the window pass, after the scene went offscreen. Colour
    // attachment only (swapchain format, no depth), viewport and scissor set
    // to the window extent.
    using OverlayRecorder = std::function<void(vk::raii::CommandBuffer &, const OverlayContext &)>;

    // CPU copy of the last viewport image, 4 bytes per texel, rows tightly
    // packed. `format` says the channel order (BGRA or RGBA, sRGB or not).
    struct CapturedImage {
        vk::Extent2D extent;
        vk::Format format{};
        std::vector<uint8_t> pixels;
    };
}

#endif // YORK_FRAME_OVERLAY_HXX
