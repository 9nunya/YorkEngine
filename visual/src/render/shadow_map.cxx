#include "render/shadow_map.hxx"

#include <stdexcept>

#include "util/vulkan.hxx"

namespace york::render {
    ShadowMap::ShadowMap(Device &device, const vk::Format depthFormat)
        : device_{device}, format_{depthFormat} {
        const auto formatProperties = device_.getPhysicalDevice().getFormatProperties(format_);
        if (!(formatProperties.optimalTilingFeatures & vk::FormatFeatureFlagBits::eDepthStencilAttachment))
            throw std::runtime_error("shadow map depth format is not supported as a depth attachment");
        if (!(formatProperties.optimalTilingFeatures & vk::FormatFeatureFlagBits::eSampledImage))
            throw std::runtime_error("shadow map depth format is not supported as a sampled image");

        const vk::ImageCreateInfo imageInfo{
            .imageType = vk::ImageType::e2D,
            .format = format_,
            .extent = {extent_, extent_, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            // Sampled so the fragment shader can compare against the stored depth.
            .usage = vk::ImageUsageFlagBits::eDepthStencilAttachment |
                     vk::ImageUsageFlagBits::eSampled,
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
                .aspectMask = vk::ImageAspectFlagBits::eDepth,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        };
        imageView_ = device_.getDevice().createImageView(viewInfo);

        // The shader performs explicit depth comparisons. This avoids requiring
        // optional comparison-sampler support on portability implementations.
        const vk::SamplerCreateInfo samplerInfo{
            // The shader performs its own PCF taps, so use nearest depth samples.
            .magFilter = vk::Filter::eNearest,
            .minFilter = vk::Filter::eNearest,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToBorder,
            .addressModeV = vk::SamplerAddressMode::eClampToBorder,
            .addressModeW = vk::SamplerAddressMode::eClampToBorder,
            .mipLodBias = 0.0f,
            .anisotropyEnable = false,
            .maxAnisotropy = 1.0f,
            .compareEnable = false,
            .compareOp = vk::CompareOp::eNever,
            .minLod = 0.0f,
            .maxLod = 0.0f,
            .borderColor = vk::BorderColor::eFloatOpaqueWhite, // outside the map = lit
            .unnormalizedCoordinates = false,
        };
        sampler_ = device_.getDevice().createSampler(samplerInfo);
    }
}
