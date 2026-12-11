#include "render/screen_effects.hxx"

#include <algorithm>
#include <array>

#include <glm/glm.hpp>

#include "util/logger.hxx"
#include "util/vulkan.hxx"

namespace york::render {
    namespace {
        // std430 push block of vignette.frag.
        struct VignetteConstants {
            glm::vec4 colorIntensity;
            glm::vec4 shape;
            glm::vec4 flags;
        };
        static_assert(sizeof(VignetteConstants) == 48);

        void barrier(vk::raii::CommandBuffer &commandBuffer, const vk::Image image,
                     const vk::ImageLayout oldLayout, const vk::ImageLayout newLayout,
                     const vk::PipelineStageFlags srcStage, const vk::AccessFlags srcAccess,
                     const vk::PipelineStageFlags dstStage, const vk::AccessFlags dstAccess) {
            const vk::ImageMemoryBarrier imageBarrier{
                .srcAccessMask = srcAccess,
                .dstAccessMask = dstAccess,
                .oldLayout = oldLayout,
                .newLayout = newLayout,
                .srcQueueFamilyIndex = vk::QueueFamilyIgnored,
                .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
                .image = image,
                .subresourceRange = {
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1,
                },
            };
            commandBuffer.pipelineBarrier(srcStage, dstStage, vk::DependencyFlags{}, nullptr, nullptr, imageBarrier);
        }

        void blit(vk::raii::CommandBuffer &commandBuffer, const vk::Image from, const vk::Extent2D fromExtent,
                  const vk::Image to, const vk::Extent2D toExtent) {
            const vk::ImageSubresourceLayers layers{
                .aspectMask = vk::ImageAspectFlagBits::eColor, .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1,
            };
            const vk::ImageBlit region{
                .srcSubresource = layers,
                .srcOffsets = std::array{vk::Offset3D{0, 0, 0},
                    vk::Offset3D{static_cast<int32_t>(fromExtent.width), static_cast<int32_t>(fromExtent.height), 1}},
                .dstSubresource = layers,
                .dstOffsets = std::array{vk::Offset3D{0, 0, 0},
                    vk::Offset3D{static_cast<int32_t>(toExtent.width), static_cast<int32_t>(toExtent.height), 1}},
            };
            commandBuffer.blitImage(from, vk::ImageLayout::eTransferSrcOptimal, to, vk::ImageLayout::eTransferDstOptimal,
                                    region, vk::Filter::eLinear);
        }
    }

    ScreenEffects::ScreenEffects(Device &device, const RenderPipeline &pipeline)
        : device_{device}, pipeline_{pipeline}, format_{pipeline.getColorFormat()} {
        const vk::FormatProperties properties = device_.getPhysicalDevice().getFormatProperties(format_);
        constexpr vk::FormatFeatureFlags needed =
            vk::FormatFeatureFlagBits::eBlitSrc | vk::FormatFeatureFlagBits::eBlitDst |
            vk::FormatFeatureFlagBits::eSampledImage | vk::FormatFeatureFlagBits::eSampledImageFilterLinear;
        canBlit_ = (properties.optimalTilingFeatures & needed) == needed;
        if (!canBlit_)
            LOG_INFO("screen effects: {} cannot be blitted, vignettes draw without blur", vk::to_string(format_));

        const vk::DescriptorSetLayoutBinding binding{
            .binding = 0,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eFragment,
        };
        setLayout_ = device_.getDevice().createDescriptorSetLayout(
            vk::DescriptorSetLayoutCreateInfo{.bindingCount = 1, .pBindings = &binding});

        const vk::DescriptorPoolSize poolSize{
            .type = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = kSlots,
        };
        descriptorPool_ = device_.getDevice().createDescriptorPool(vk::DescriptorPoolCreateInfo{
            .flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
            .maxSets = kSlots, .poolSizeCount = 1, .pPoolSizes = &poolSize,
        });

        sampler_ = device_.getDevice().createSampler(vk::SamplerCreateInfo{
            .magFilter = vk::Filter::eLinear,
            .minFilter = vk::Filter::eLinear,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
            .maxAnisotropy = 1.0f,
            .compareOp = vk::CompareOp::eNever,
            .borderColor = vk::BorderColor::eFloatOpaqueBlack,
        });

        createPipeline();
    }

    ScreenEffects::~ScreenEffects() = default;

    void ScreenEffects::createPipeline() {
        const vk::PushConstantRange push{
            .stageFlags = vk::ShaderStageFlagBits::eFragment, .offset = 0, .size = sizeof(VignetteConstants),
        };
        const vk::DescriptorSetLayout setLayout = *setLayout_;
        layout_ = device_.getDevice().createPipelineLayout(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1, .pSetLayouts = &setLayout, .pushConstantRangeCount = 1, .pPushConstantRanges = &push,
        });

        const std::array stages{
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eVertex, .module = pipeline_.shaderModule("vignette.vert"), .pName = "main",
            },
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eFragment, .module = pipeline_.shaderModule("vignette.frag"), .pName = "main",
            },
        };
        // No vertex input: the vertex shader makes its triangle from the index.
        const vk::PipelineVertexInputStateCreateInfo vertexInput{};
        constexpr vk::PipelineInputAssemblyStateCreateInfo inputAssembly{
            .topology = vk::PrimitiveTopology::eTriangleList,
        };
        constexpr vk::PipelineViewportStateCreateInfo viewportState{.viewportCount = 1, .scissorCount = 1};
        vk::PipelineRasterizationStateCreateInfo rasterization;
        rasterization.polygonMode = vk::PolygonMode::eFill;
        rasterization.cullMode = vk::CullModeFlagBits::eNone;
        rasterization.frontFace = vk::FrontFace::eCounterClockwise;
        rasterization.lineWidth = 1.0f;
        constexpr vk::PipelineMultisampleStateCreateInfo multisample{
            .rasterizationSamples = vk::SampleCountFlagBits::e1,
        };
        const vk::PipelineDepthStencilStateCreateInfo depthStencil{};
        // Ordinary alpha blending; the shader works out the colour and alpha
        // that give "blurred, then tinted" over what is already there.
        const vk::PipelineColorBlendAttachmentState blend{
            .blendEnable = true,
            .srcColorBlendFactor = vk::BlendFactor::eSrcAlpha,
            .dstColorBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha,
            .colorBlendOp = vk::BlendOp::eAdd,
            .srcAlphaBlendFactor = vk::BlendFactor::eZero,
            .dstAlphaBlendFactor = vk::BlendFactor::eOne,
            .alphaBlendOp = vk::BlendOp::eAdd,
            .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                              vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
        };
        const vk::PipelineColorBlendStateCreateInfo colorBlend{.attachmentCount = 1, .pAttachments = &blend};
        constexpr vk::DynamicState dynamicStates[]{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
        const vk::PipelineDynamicStateCreateInfo dynamic{
            .dynamicStateCount = static_cast<uint32_t>(std::size(dynamicStates)), .pDynamicStates = dynamicStates,
        };
        // Colour only: the effect pass runs after the scene's depth is done.
        vk::PipelineRenderingCreateInfo rendering;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachmentFormats = &format_;

        vk::GraphicsPipelineCreateInfo createInfo;
        createInfo.pNext = &rendering;
        createInfo.stageCount = static_cast<uint32_t>(stages.size());
        createInfo.pStages = stages.data();
        createInfo.pVertexInputState = &vertexInput;
        createInfo.pInputAssemblyState = &inputAssembly;
        createInfo.pViewportState = &viewportState;
        createInfo.pRasterizationState = &rasterization;
        createInfo.pMultisampleState = &multisample;
        createInfo.pDepthStencilState = &depthStencil;
        createInfo.pColorBlendState = &colorBlend;
        createInfo.pDynamicState = &dynamic;
        createInfo.layout = *layout_;
        vignettePipeline_ = device_.getDevice().createGraphicsPipeline(nullptr, createInfo);
        LOG_INFO("created vignette screen-effect pipeline");
    }

    void ScreenEffects::rebuildSlot(Slot &slot, const vk::Extent2D extent) {
        slot.descriptorSet = nullptr;
        slot.extent = extent;
        slot.initialised = false;
        vk::Extent2D size = extent;
        for (Level &level : slot.levels) {
            size = vk::Extent2D{std::max(1u, size.width / 2), std::max(1u, size.height / 2)};
            level.view = nullptr;
            level.image = nullptr;
            level.memory = nullptr;
            level.extent = size;
            level.image = device_.getDevice().createImage(vk::ImageCreateInfo{
                .imageType = vk::ImageType::e2D,
                .format = format_,
                .extent = {size.width, size.height, 1},
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = vk::SampleCountFlagBits::e1,
                .tiling = vk::ImageTiling::eOptimal,
                .usage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst |
                         vk::ImageUsageFlagBits::eSampled,
                .sharingMode = vk::SharingMode::eExclusive,
                .initialLayout = vk::ImageLayout::eUndefined,
            });
            const vk::MemoryRequirements requirements = level.image.getMemoryRequirements();
            level.memory = device_.getDevice().allocateMemory(vk::MemoryAllocateInfo{
                .allocationSize = requirements.size,
                .memoryTypeIndex = util::vulkan::findMemoryType(
                    device_, requirements.memoryTypeBits, vk::MemoryPropertyFlagBits::eDeviceLocal),
            });
            level.image.bindMemory(*level.memory, 0);
            level.view = device_.getDevice().createImageView(vk::ImageViewCreateInfo{
                .image = *level.image,
                .viewType = vk::ImageViewType::e2D,
                .format = format_,
                .subresourceRange = {
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1,
                },
            });
        }

        const vk::DescriptorSetLayout setLayout = *setLayout_;
        auto sets = device_.getDevice().allocateDescriptorSets(vk::DescriptorSetAllocateInfo{
            .descriptorPool = *descriptorPool_, .descriptorSetCount = 1, .pSetLayouts = &setLayout,
        });
        slot.descriptorSet = std::move(sets.front());
        const vk::DescriptorImageInfo imageInfo{
            .sampler = *sampler_,
            .imageView = *slot.levels.back().view,
            .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        };
        device_.getDevice().updateDescriptorSets(vk::WriteDescriptorSet{
            .dstSet = *slot.descriptorSet,
            .dstBinding = 0,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            .pImageInfo = &imageInfo,
        }, {});
    }

    void ScreenEffects::record(vk::raii::CommandBuffer &commandBuffer, const uint32_t slotIndex,
                               const vk::Image colorImage, const vk::ImageView colorView, const vk::Extent2D extent,
                               const bool colorIsTransferSource, const std::span<const ScreenVignette> vignettes) {
        float blur = 0.0f;
        bool any = false;
        for (const ScreenVignette &vignette : vignettes) {
            if (vignette.intensity <= 0.0f && vignette.blur <= 0.0f) continue;
            any = true;
            blur = std::max(blur, vignette.blur);
        }
        if (!any || extent.width == 0 || extent.height == 0) return;

        Slot &slot = slots_[slotIndex % kSlots];
        if (!*slot.descriptorSet || slot.extent != extent) rebuildSlot(slot, extent);

        const bool blurring = blur > 0.0f && canBlit_ && colorIsTransferSource;
        if (blurring) {
            // The finished scene, down three times: 1/2, 1/4, 1/8.
            barrier(commandBuffer, colorImage, vk::ImageLayout::eColorAttachmentOptimal,
                    vk::ImageLayout::eTransferSrcOptimal,
                    vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite,
                    vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferRead);
            vk::Image from = colorImage;
            vk::Extent2D fromExtent = extent;
            for (size_t index = 0; index < slot.levels.size(); ++index) {
                Level &level = slot.levels[index];
                // Last frame this level was either sampled (the smallest) or
                // only copied from; its contents are about to be replaced.
                barrier(commandBuffer, *level.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                        vk::PipelineStageFlagBits::eTransfer | vk::PipelineStageFlagBits::eFragmentShader,
                        vk::AccessFlagBits::eNone,
                        vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite);
                blit(commandBuffer, from, fromExtent, *level.image, level.extent);
                const bool last = index + 1 == slot.levels.size();
                barrier(commandBuffer, *level.image, vk::ImageLayout::eTransferDstOptimal,
                        last ? vk::ImageLayout::eShaderReadOnlyOptimal : vk::ImageLayout::eTransferSrcOptimal,
                        vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite,
                        last ? vk::PipelineStageFlagBits::eFragmentShader : vk::PipelineStageFlagBits::eTransfer,
                        last ? vk::AccessFlagBits::eShaderRead : vk::AccessFlagBits::eTransferRead);
                from = *level.image;
                fromExtent = level.extent;
            }
            barrier(commandBuffer, colorImage, vk::ImageLayout::eTransferSrcOptimal,
                    vk::ImageLayout::eColorAttachmentOptimal,
                    vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferRead,
                    vk::PipelineStageFlagBits::eColorAttachmentOutput,
                    vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite);
            slot.initialised = true;
        } else {
            // Nothing to blur from: the sampled level only has to be in a
            // valid layout (the shader weights it by zero).
            barrier(commandBuffer, *slot.levels.back().image, vk::ImageLayout::eUndefined,
                    vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits::eTopOfPipe | vk::PipelineStageFlagBits::eFragmentShader,
                    vk::AccessFlagBits::eNone,
                    vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead);
            // The scene's colour writes must land before blending reads them.
            barrier(commandBuffer, colorImage, vk::ImageLayout::eColorAttachmentOptimal,
                    vk::ImageLayout::eColorAttachmentOptimal,
                    vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite,
                    vk::PipelineStageFlagBits::eColorAttachmentOutput,
                    vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite);
        }

        vk::RenderingAttachmentInfo colorAttachment;
        colorAttachment.imageView = colorView;
        colorAttachment.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
        colorAttachment.loadOp = vk::AttachmentLoadOp::eLoad;
        colorAttachment.storeOp = vk::AttachmentStoreOp::eStore;
        vk::RenderingInfo renderingInfo;
        renderingInfo.renderArea = vk::Rect2D{{0, 0}, extent};
        renderingInfo.layerCount = 1;
        renderingInfo.colorAttachmentCount = 1;
        renderingInfo.pColorAttachments = &colorAttachment;
        commandBuffer.beginRendering(renderingInfo);

        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *vignettePipeline_);
        commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *layout_, 0, *slot.descriptorSet, {});
        // Top-left origin: the triangle's (0, 0) is the image's first texel.
        commandBuffer.setViewport(0, vk::Viewport(0.0f, 0.0f, static_cast<float>(extent.width),
                                                  static_cast<float>(extent.height), 0.0f, 1.0f));
        commandBuffer.setScissor(0, vk::Rect2D{{0, 0}, extent});

        const bool srgb = format_ == vk::Format::eB8G8R8A8Srgb || format_ == vk::Format::eR8G8B8A8Srgb;
        const float aspect = static_cast<float>(extent.width) / static_cast<float>(extent.height);
        for (const ScreenVignette &vignette : vignettes) {
            if (vignette.intensity <= 0.0f && vignette.blur <= 0.0f) continue;
            const VignetteConstants constants{
                .colorIntensity = glm::vec4{glm::clamp(vignette.color, 0.0f, 1.0f), std::clamp(vignette.intensity, 0.0f, 1.0f)},
                .shape = glm::vec4{std::max(vignette.radius, 0.0f), std::max(vignette.softness, 0.0f),
                                   blurring ? std::clamp(vignette.blur, 0.0f, 1.0f) : 0.0f, aspect},
                .flags = glm::vec4{srgb ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f},
            };
            commandBuffer.pushConstants<VignetteConstants>(*layout_, vk::ShaderStageFlagBits::eFragment, 0, constants);
            commandBuffer.draw(3, 1, 0, 0);
        }
        commandBuffer.endRendering();
    }
}
