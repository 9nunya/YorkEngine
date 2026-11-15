#ifndef YORK_RENDER_TARGET_HXX
#define YORK_RENDER_TARGET_HXX

#include <memory>

#include "render/depth_buffer.hxx"
#include "render/device.hxx"

namespace york::render {
    // Offscreen color + depth pair the scene pass can draw into instead of a
    // swapchain image. The color image is sampled afterwards (the editor
    // viewport panel, later a part surface), so it carries sampled and
    // transfer-source usage on top of the attachment usage.
    class RenderTarget {
    public:
        RenderTarget(Device &device, vk::Extent2D extent,
                     vk::Format colorFormat, vk::Format depthFormat);
        RenderTarget(const RenderTarget &) = delete;
        RenderTarget &operator=(const RenderTarget &) = delete;
        RenderTarget(RenderTarget &&) = delete;
        RenderTarget &operator=(RenderTarget &&) = delete;

        [[nodiscard]] inline vk::Image image() const
            { return *image_; }
        [[nodiscard]] inline vk::ImageView view() const
            { return *imageView_; }
        [[nodiscard]] inline const vk::raii::Sampler &sampler() const
            { return sampler_; }
        [[nodiscard]] inline const DepthBuffer &depth() const
            { return *depthBuffer_; }
        [[nodiscard]] inline vk::Extent2D extent() const
            { return extent_; }
        [[nodiscard]] inline vk::Format format() const
            { return format_; }

    private:
        Device &device_;
        vk::Extent2D extent_;
        vk::Format format_;
        vk::raii::DeviceMemory memory_{nullptr};
        vk::raii::Image image_{nullptr};
        vk::raii::ImageView imageView_{nullptr};
        vk::raii::Sampler sampler_{nullptr};
        std::unique_ptr<DepthBuffer> depthBuffer_;
    };
}

#endif // YORK_RENDER_TARGET_HXX
