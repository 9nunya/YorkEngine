#include "render/render_target.hxx"

#include <stdexcept>

#include "util/vulkan.hxx"

namespace york::render {
    RenderTarget::RenderTarget(Device &device, const vk::Extent2D extent,
                               const vk::Format colorFormat, const vk::Format depthFormat)
        : device_{device}, extent_{extent}, format_{colorFormat} {
        if (extent_.width == 0 || extent_.height == 0)
            throw std::invalid_argument("render target extent must not be empty");

        // The pipelines are built against the swapchain colour format, so the
        // target reuses it; that format has to work offscreen as well.
        const auto formatProperties = device_.getPhysicalDevice().getFormatProperties(format_);
        constexpr vk::FormatFeatureFlags requiredFeatures =
            vk::FormatFeatureFlagBits::eColorAttachment |
            vk::FormatFeatureFlagBits::eSampledImage |
            vk::FormatFeatureFlagBits::eSampledImageFilterLinear |
            vk::FormatFeatureFlagBits::eTransferSrc;
        if ((formatProperties.optimalTilingFeatures & requiredFeatures) != requiredFeatures)
            throw std::runtime_error("render target colour format " + vk::to_string(format_) +
                                     " cannot be used as a sampled offscreen attachment");

        const vk::ImageCreateInfo imageInfo{
            .imageType = vk::ImageType::e2D,
            .format = format_,
            .extent = {extent_.width, extent_.height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            // Drawn by the scene pass, sampled by whoever displays it, copied
            // out when the viewport is captured.
            .usage = vk::ImageUsageFlagBits::eColorAttachment |
                     vk::ImageUsageFlagBits::eSampled |
                     vk::ImageUsageFlagBits::eTransferSrc,
            .sharingMode = vk::SharingMode::eExclusive,
            .initialLayout = vk::ImageLayout::eUndefined,
        };
        image_ = device_.getDevice().createImage(imageInfo);

        const vk::MemoryRequirements requirements = image_.getMemoryRequirements();
        const vk::MemoryAllocateInfo allocateInfo{
            .allocationSize = requirements.size,
            .memoryTypeIndex = util::vulkan::findMemoryType(
                device_, requirements.memoryTypeBits, vk::MemoryPropertyFlagBits::eDeviceLocal),
        };
        memory_ = device_.getDevice().allocateMemory(allocateInfo);
        image_.bindMemory(*memory_, 0);

        const vk::ImageViewCreateInfo viewInfo{
            .image = *image_,
            .viewType = vk::ImageViewType::e2D,
            .format = format_,
            .components = {
                .r = vk::ComponentSwizzle::eIdentity,
                .g = vk::ComponentSwizzle::eIdentity,
                .b = vk::ComponentSwizzle::eIdentity,
                .a = vk::ComponentSwizzle::eIdentity,
            },
            .subresourceRange = {
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        };
        imageView_ = device_.getDevice().createImageView(viewInfo);

        // The panel showing the image is usually not pixel-exact while it is
        // being resized, so filter linearly and never wrap at the edges.
        const vk::SamplerCreateInfo samplerInfo{
            .magFilter = vk::Filter::eLinear,
            .minFilter = vk::Filter::eLinear,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
            .mipLodBias = 0.0f,
            .anisotropyEnable = false,
            .maxAnisotropy = 1.0f,
            .compareEnable = false,
            .compareOp = vk::CompareOp::eNever,
            .minLod = 0.0f,
            .maxLod = 0.0f,
            .borderColor = vk::BorderColor::eFloatOpaqueBlack,
            .unnormalizedCoordinates = false,
        };
        sampler_ = device_.getDevice().createSampler(samplerInfo);

        depthBuffer_ = std::make_unique<DepthBuffer>(device_, extent_, depthFormat);
    }
}
