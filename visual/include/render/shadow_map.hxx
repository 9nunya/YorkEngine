#ifndef YORK_SHADOW_MAP_HXX
#define YORK_SHADOW_MAP_HXX

#include "render/device.hxx"

namespace york::render {
    // Light-space depth shadow map for the single directional light. The
    // fragment shader samples stored depth and performs explicit comparisons.
    class ShadowMap {
    public:
        // size: atlas edge (0 = default 4096). YORK_SHADOW_SIZE overrides.
        ShadowMap(Device &device, vk::Format depthFormat, uint32_t size = 0);
        ShadowMap(const ShadowMap &) = delete;
        ShadowMap &operator=(const ShadowMap &) = delete;
        ShadowMap(ShadowMap &&) = delete;
        ShadowMap &operator=(ShadowMap &&) = delete;

        [[nodiscard]] inline vk::Image image() const
            { return *image_; }
        [[nodiscard]] inline vk::ImageView view() const
            { return *imageView_; }
        [[nodiscard]] inline const vk::raii::Sampler &sampler() const
            { return sampler_; }
        [[nodiscard]] inline vk::Extent2D extent() const
            { return {extent_, extent_}; }

    private:
        // Four 2048 cascades in a 2x2 atlas.
        // Atlas edge (four cascades as quadrants). YORK_SHADOW_SIZE overrides.
        uint32_t extent_{4096};

        Device &device_;
        vk::Format format_;
        vk::raii::DeviceMemory memory_{nullptr};
        vk::raii::Image image_{nullptr};
        vk::raii::ImageView imageView_{nullptr};
        vk::raii::Sampler sampler_{nullptr};
    };
}

#endif // YORK_SHADOW_MAP_HXX
