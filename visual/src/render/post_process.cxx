#include "render/post_process.hxx"
#include "render/gpu_markers.hxx"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#include <glm/glm.hpp>
#include <glm/gtc/packing.hpp>

#include "util/logger.hxx"
#include "util/vulkan.hxx"

namespace york::render {
    namespace {
        constexpr vk::Format kBloomFormat = RenderPipeline::kSceneColorFormat;
        constexpr vk::Format kLuminanceFormat = vk::Format::eR16Sfloat;
        // The luminance the eye's adaptation is exposed to.
        constexpr float kAdaptedGrey = 0.28f;
        // The exposure from which on the eye no longer makes up for all of it.
        constexpr float kDimFrom = 3.4f;
        // How far above what the eye is adapted to one point still counts.
        constexpr float kMeterMost = 32.0f;
        // Each bloom level's share against all the wider ones.
        constexpr float kBloomSpread = 0.6f;

        void barrier(vk::raii::CommandBuffer &commandBuffer, const vk::Image image,
                     const vk::ImageLayout oldLayout, const vk::ImageLayout newLayout,
                     const vk::PipelineStageFlags srcStage, const vk::AccessFlags srcAccess,
                     const vk::PipelineStageFlags dstStage, const vk::AccessFlags dstAccess,
                     const uint32_t baseMip = 0, const uint32_t mipCount = 1,
                     const vk::ImageAspectFlags aspect = vk::ImageAspectFlagBits::eColor) {
            const vk::ImageMemoryBarrier imageBarrier{
                .srcAccessMask = srcAccess,
                .dstAccessMask = dstAccess,
                .oldLayout = oldLayout,
                .newLayout = newLayout,
                .srcQueueFamilyIndex = vk::QueueFamilyIgnored,
                .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
                .image = image,
                .subresourceRange = {
                    .aspectMask = aspect,
                    .baseMipLevel = baseMip, .levelCount = mipCount, .baseArrayLayer = 0, .layerCount = 1,
                },
            };
            commandBuffer.pipelineBarrier(srcStage, dstStage, vk::DependencyFlags{}, nullptr, nullptr, imageBarrier);
        }

        void beginColorPass(vk::raii::CommandBuffer &commandBuffer, const vk::ImageView view,
                            const vk::Extent2D extent, const vk::AttachmentLoadOp load) {
            vk::RenderingAttachmentInfo attachment;
            attachment.imageView = view;
            attachment.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
            attachment.loadOp = load;
            attachment.storeOp = vk::AttachmentStoreOp::eStore;
            attachment.clearValue = vk::ClearValue{.color = {.float32 = std::array<float, 4>{0, 0, 0, 1}}};
            vk::RenderingInfo info;
            info.renderArea = vk::Rect2D{{0, 0}, extent};
            info.layerCount = 1;
            info.colorAttachmentCount = 1;
            info.pColorAttachments = &attachment;
            commandBuffer.beginRendering(info);
            // Top-left origin: vUv (0, 0) is the first texel, as everywhere
            // the scene image is sampled.
            commandBuffer.setViewport(0, vk::Viewport(0.0f, 0.0f, static_cast<float>(extent.width),
                                                      static_cast<float>(extent.height), 0.0f, 1.0f));
            commandBuffer.setScissor(0, vk::Rect2D{{0, 0}, extent});
        }

        [[nodiscard]] bool isSrgb(const vk::Format format) {
            return format == vk::Format::eB8G8R8A8Srgb || format == vk::Format::eR8G8B8A8Srgb;
        }

        // FXAA's tonemapped picture: encoded the way the output is, by the format
        // or by the tonemap shader, its luma in alpha.
        vk::Format fxaaFormat(const vk::Format output) {
            return isSrgb(output) ? vk::Format::eR8G8B8A8Srgb : vk::Format::eR8G8B8A8Unorm;
        }
    }

    PostProcess::PostProcess(Device &device, const RenderPipeline &pipeline)
        : device_{device}, pipeline_{pipeline}, outputFormat_{pipeline.getColorFormat()} {
        // Blit-averaging the log-luminance needs linear blits of R16F; the
        // format is required to support them, but stay honest if not.
        const vk::FormatProperties properties =
            device_.getPhysicalDevice().getFormatProperties(kLuminanceFormat);
        constexpr vk::FormatFeatureFlags needed =
            vk::FormatFeatureFlagBits::eBlitSrc | vk::FormatFeatureFlagBits::eBlitDst |
            vk::FormatFeatureFlagBits::eColorAttachment | vk::FormatFeatureFlagBits::eSampledImageFilterLinear;
        canMeasureLuminance_ = (properties.optimalTilingFeatures & needed) == needed;
        if (!canMeasureLuminance_)
            LOG_INFO("post process: {} cannot be blit-averaged, auto exposure is off",
                     vk::to_string(kLuminanceFormat));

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

        const vk::DescriptorSetLayoutBinding single{
            .binding = 0, .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment,
        };
        singleLayout_ = device_.getDevice().createDescriptorSetLayout(
            vk::DescriptorSetLayoutCreateInfo{.bindingCount = 1, .pBindings = &single});
        const std::array tonemapBindings{
            single,
            vk::DescriptorSetLayoutBinding{
                .binding = 1, .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment,
            },
        };
        tonemapLayout_ = device_.getDevice().createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo{
            .bindingCount = static_cast<uint32_t>(tonemapBindings.size()), .pBindings = tonemapBindings.data()});

        // Per slot: tonemap (2 images), luminance, and two chains of sets.
        constexpr uint32_t setsPerSlot = 2 + 2 * kMaxBloomLevels;
        const vk::DescriptorPoolSize poolSize{
            .type = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = kSlots * (setsPerSlot + 1) + 2,
        };
        pool_ = device_.getDevice().createDescriptorPool(vk::DescriptorPoolCreateInfo{
            .flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
            .maxSets = kSlots * setsPerSlot + 2, .poolSizeCount = 1, .pPoolSizes = &poolSize,
        });

        depthSampler_ = device_.getDevice().createSampler(vk::SamplerCreateInfo{
            .magFilter = vk::Filter::eNearest,
            .minFilter = vk::Filter::eNearest,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
            .maxAnisotropy = 1.0f,
            .compareOp = vk::CompareOp::eNever,
            .borderColor = vk::BorderColor::eFloatOpaqueWhite,
        });
        std::array<vk::DescriptorSetLayoutBinding, 4> cinematicBindings{};
        for (uint32_t binding = 0; binding < cinematicBindings.size(); ++binding)
            cinematicBindings[binding] = {
                .binding = binding, .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment,
            };
        cinematicLayout_ = device_.getDevice().createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo{
            .bindingCount = static_cast<uint32_t>(cinematicBindings.size()), .pBindings = cinematicBindings.data()});
        constexpr uint32_t cinematicSets = 11;
        const vk::DescriptorPoolSize cinematicPoolSize{
            .type = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = kSlots * cinematicSets * 4,
        };
        cinematicPool_ = device_.getDevice().createDescriptorPool(vk::DescriptorPoolCreateInfo{
            .flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
            .maxSets = kSlots * cinematicSets, .poolSizeCount = 1, .pPoolSizes = &cinematicPoolSize,
        });

        std::array<vk::DescriptorSetLayoutBinding, 4> reflectionBindings{};
        for (uint32_t binding = 0; binding < reflectionBindings.size(); ++binding)
            reflectionBindings[binding] = vk::DescriptorSetLayoutBinding{
                .binding = binding, .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment};
        reflectionLayout_ = device_.getDevice().createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo{
            .bindingCount = static_cast<uint32_t>(reflectionBindings.size()), .pBindings = reflectionBindings.data()});
        const vk::DescriptorPoolSize reflectionPoolSize{
            .type = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = kSlots * 2 * 4 * 2,
        };
        reflectionPool_ = device_.getDevice().createDescriptorPool(vk::DescriptorPoolCreateInfo{
            .flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
            .maxSets = kSlots * 2 * 2, .poolSizeCount = 1, .pPoolSizes = &reflectionPoolSize,
        });

        createPipelines();
    }

    PostProcess::~PostProcess() {
        for (Slot &slot : slots_) {
            if (slot.readbackMapped != nullptr)
                slot.readbackMemory.unmapMemory();
            if (slot.focusMapped != nullptr)
                slot.focusMemory.unmapMemory();
        }
    }

    vk::raii::Pipeline PostProcess::buildPipeline(const char *fragment, const vk::Format format,
                                                  const vk::raii::PipelineLayout &layout, const bool additive,
                                                  const bool subtract, const bool mixed) const {
        const std::array stages{
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eVertex, .module = pipeline_.shaderModule("fullscreen.vert"),
                .pName = "main",
            },
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eFragment, .module = pipeline_.shaderModule(fragment),
                .pName = "main",
            },
        };
        const vk::PipelineVertexInputStateCreateInfo vertexInput{};
        constexpr vk::PipelineInputAssemblyStateCreateInfo inputAssembly{.topology = vk::PrimitiveTopology::eTriangleList};
        constexpr vk::PipelineViewportStateCreateInfo viewportState{.viewportCount = 1, .scissorCount = 1};
        vk::PipelineRasterizationStateCreateInfo rasterization;
        rasterization.polygonMode = vk::PolygonMode::eFill;
        rasterization.cullMode = vk::CullModeFlagBits::eNone;
        rasterization.frontFace = vk::FrontFace::eCounterClockwise;
        rasterization.lineWidth = 1.0f;
        constexpr vk::PipelineMultisampleStateCreateInfo multisample{.rasterizationSamples = vk::SampleCountFlagBits::e1};
        const vk::PipelineDepthStencilStateCreateInfo depthStencil{};
        const vk::PipelineColorBlendAttachmentState blend{
            .blendEnable = additive || subtract || mixed,
            .srcColorBlendFactor = mixed ? vk::BlendFactor::eSrcAlpha : vk::BlendFactor::eOne,
            .dstColorBlendFactor = mixed ? vk::BlendFactor::eOneMinusSrcAlpha : vk::BlendFactor::eOne,
            // Subtract: what is already there minus the output.
            .colorBlendOp = subtract ? vk::BlendOp::eReverseSubtract : vk::BlendOp::eAdd,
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
        vk::PipelineRenderingCreateInfo rendering;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachmentFormats = &format;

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
        createInfo.layout = *layout;
        return device_.getDevice().createGraphicsPipeline(nullptr, createInfo);
    }

    void PostProcess::createPipelines() {
        const vk::PushConstantRange push{
            .stageFlags = vk::ShaderStageFlagBits::eFragment, .offset = 0, .size = sizeof(glm::vec4),
        };
        const vk::DescriptorSetLayout single = *singleLayout_;
        singlePipelineLayout_ = device_.getDevice().createPipelineLayout(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1, .pSetLayouts = &single, .pushConstantRangeCount = 1, .pPushConstantRanges = &push,
        });
        const vk::DescriptorSetLayout tonemap = *tonemapLayout_;
        const vk::PushConstantRange tonemapPush{
            .stageFlags = vk::ShaderStageFlagBits::eFragment, .offset = 0, .size = sizeof(TonemapConstants),
        };
        tonemapPipelineLayout_ = device_.getDevice().createPipelineLayout(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1, .pSetLayouts = &tonemap, .pushConstantRangeCount = 1, .pPushConstantRanges = &tonemapPush,
        });
        downPipeline_ = buildPipeline("bloom_down.frag", kBloomFormat, singlePipelineLayout_, false);
        upPipeline_ = buildPipeline("bloom_up.frag", kBloomFormat, singlePipelineLayout_, false, false, true);
        luminancePipeline_ = buildPipeline("luminance.frag", kLuminanceFormat, singlePipelineLayout_, false);
        tonemapPipeline_ = buildPipeline("tonemap.frag", outputFormat_, tonemapPipelineLayout_, false);
        tonemapLdrPipeline_ = buildPipeline("tonemap.frag", RenderPipeline::kSceneColorFormat, tonemapPipelineLayout_, false);
        presentPipeline_ = buildPipeline("aa_present.frag", outputFormat_, singlePipelineLayout_, false);
        tonemapFxaaPipeline_ = buildPipeline("tonemap.frag", fxaaFormat(outputFormat_), tonemapPipelineLayout_, false);

        const vk::PushConstantRange cinematicPush{
            .stageFlags = vk::ShaderStageFlagBits::eFragment, .offset = 0, .size = sizeof(CinematicConstants),
        };
        const vk::DescriptorSetLayout cinematic = *cinematicLayout_;
        cinematicPipelineLayout_ = device_.getDevice().createPipelineLayout(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1, .pSetLayouts = &cinematic, .pushConstantRangeCount = 1,
            .pPushConstantRanges = &cinematicPush,
        });
        constexpr vk::Format hdr = RenderPipeline::kSceneColorFormat;
        raysMaskPipeline_ = buildPipeline("sun_rays_mask.frag", hdr, cinematicPipelineLayout_, false);
        raysBlurPipeline_ = buildPipeline("sun_rays_blur.frag", hdr, cinematicPipelineLayout_, false);
        raysApplyPipeline_ = buildPipeline("sun_rays_apply.frag", hdr, cinematicPipelineLayout_, true);
        cocPipeline_ = buildPipeline("dof_coc.frag", hdr, cinematicPipelineLayout_, false);
        bokehPipeline_ = buildPipeline("dof_blur.frag", hdr, cinematicPipelineLayout_, false);
        dofApplyPipeline_ = buildPipeline("dof_apply.frag", hdr, cinematicPipelineLayout_, false);
        motionPipeline_ = buildPipeline("motion_blur.frag", hdr, cinematicPipelineLayout_, false);
        motionTilesPipeline_ = buildPipeline("motion_tiles.frag", RenderPipeline::kVelocityFormat, cinematicPipelineLayout_, false);
        gtaoPipeline_ = buildPipeline("gtao.frag", kLuminanceFormat, cinematicPipelineLayout_, false);
        aoApplyPipeline_ = buildPipeline("ao_apply.frag", hdr, cinematicPipelineLayout_, false, true);
        aaPipeline_ = buildPipeline("aa.frag", hdr, cinematicPipelineLayout_, false);
        fxaaPipeline_ = buildPipeline("aa.frag", outputFormat_, cinematicPipelineLayout_, false);

        const vk::PushConstantRange reflectionPush{
            .stageFlags = vk::ShaderStageFlagBits::eFragment, .offset = 0, .size = sizeof(ReflectionConstants),
        };
        const vk::DescriptorSetLayout reflection = *reflectionLayout_;
        reflectionPipelineLayout_ = device_.getDevice().createPipelineLayout(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1, .pSetLayouts = &reflection, .pushConstantRangeCount = 1,
            .pPushConstantRanges = &reflectionPush,
        });
        reflectionPipeline_ = buildPipeline("ssr.frag", hdr, reflectionPipelineLayout_, false);
        // Added onto the scene: the reflection, less the sky light the
        // surface already reflected (so the sum can be negative per channel).
        reflectionApplyPipeline_ = buildPipeline("ssr_apply.frag", hdr, reflectionPipelineLayout_, true);

        // Autofocus copies a few scene depths to the host: D32 floats only.
        const vk::FormatProperties depthProperties =
            device_.getPhysicalDevice().getFormatProperties(pipeline_.getDepthFormat());
        canReadDepth_ = pipeline_.getDepthFormat() == vk::Format::eD32Sfloat &&
                        (depthProperties.optimalTilingFeatures & vk::FormatFeatureFlagBits::eTransferSrc);
        LOG_INFO("created HDR post-process pipelines (bloom, luminance, tonemap to {})", vk::to_string(outputFormat_));
    }

    PostProcess::Image PostProcess::createImage(const vk::Extent2D extent, const vk::Format format,
                                                const vk::ImageUsageFlags usage, const uint32_t mips) const {
        Image result;
        result.extent = extent;
        result.image = device_.getDevice().createImage(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {extent.width, extent.height, 1},
            .mipLevels = mips,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = usage,
            .sharingMode = vk::SharingMode::eExclusive,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        const vk::MemoryRequirements requirements = result.image.getMemoryRequirements();
        result.memory = device_.getDevice().allocateMemory(vk::MemoryAllocateInfo{
            .allocationSize = requirements.size,
            .memoryTypeIndex = util::vulkan::findMemoryType(
                device_, requirements.memoryTypeBits, vk::MemoryPropertyFlagBits::eDeviceLocal),
        });
        result.image.bindMemory(*result.memory, 0);
        // The view covers mip 0 only: every pass renders to or samples level 0;
        // the luminance mips are only blitted.
        result.view = device_.getDevice().createImageView(vk::ImageViewCreateInfo{
            .image = *result.image,
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = {
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1,
            },
        });
        return result;
    }

    vk::raii::DescriptorSet PostProcess::singleImageSet(const vk::ImageView view) const {
        const vk::DescriptorSetLayout layout = *singleLayout_;
        auto sets = device_.getDevice().allocateDescriptorSets(vk::DescriptorSetAllocateInfo{
            .descriptorPool = *pool_, .descriptorSetCount = 1, .pSetLayouts = &layout,
        });
        const vk::DescriptorImageInfo imageInfo{
            .sampler = *sampler_, .imageView = view, .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        };
        device_.getDevice().updateDescriptorSets(vk::WriteDescriptorSet{
            .dstSet = *sets.front(), .dstBinding = 0, .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &imageInfo,
        }, {});
        return std::move(sets.front());
    }

    void PostProcess::rebuildSlot(Slot &slot, const vk::Extent2D extent) {
        // Sets first: they reference the images about to be replaced.
        slot.tonemapSet = nullptr;
        slot.luminanceSet = nullptr;
        slot.downSets.clear();
        slot.upSets.clear();
        slot.bloom.clear();
        slot.raysMaskSet = nullptr;
        slot.raysBlurSet = nullptr;
        slot.raysApplySet = nullptr;
        slot.cocSet = nullptr;
        slot.bokehSet = nullptr;
        slot.dofApplySet = nullptr;
        slot.motionSet = nullptr;
        slot.gtaoSet = nullptr;
        slot.aoApplySet = nullptr;
        slot.reflectionSet = nullptr;
        slot.reflectionApplySet = nullptr;
        slot.depthView = vk::ImageView{};
        slot.extent = extent;

        slot.scene = createImage(extent, RenderPipeline::kSceneColorFormat,
                                 vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled |
                                 vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst);
        slot.work = createImage(extent, RenderPipeline::kSceneColorFormat,
                                vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled |
                                vk::ImageUsageFlagBits::eTransferDst);
        const vk::Extent2D half{std::max(1u, extent.width / 2), std::max(1u, extent.height / 2)};
        slot.halfA = createImage(half, RenderPipeline::kSceneColorFormat,
                                 vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled);
        slot.halfB = createImage(half, RenderPipeline::kSceneColorFormat,
                                 vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled);
        const vk::Extent2D quarter{std::max(1u, extent.width / 4), std::max(1u, extent.height / 4)};
        slot.raysA = createImage(quarter, RenderPipeline::kSceneColorFormat,
                                 vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled);
        slot.raysB = createImage(quarter, RenderPipeline::kSceneColorFormat,
                                 vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled);
        slot.ambient = createImage(extent, RenderPipeline::kAmbientFormat,
                                   vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled);
        slot.velocity = createImage(extent, RenderPipeline::kVelocityFormat,
                                    vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled);
        slot.motionTiles = createImage({(extent.width + 23) / 24, (extent.height + 23) / 24},
                                       RenderPipeline::kVelocityFormat,
                                       vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled);
        slot.surface = createImage(extent, RenderPipeline::kSurfaceFormat,
                                   vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled);
        {
            const std::array layouts{*reflectionLayout_, *reflectionLayout_};
            auto sets = device_.getDevice().allocateDescriptorSets(vk::DescriptorSetAllocateInfo{
                .descriptorPool = *reflectionPool_, .descriptorSetCount = static_cast<uint32_t>(layouts.size()),
                .pSetLayouts = layouts.data()});
            slot.reflectionSet = std::move(sets[0]);
            slot.reflectionApplySet = std::move(sets[1]);
        }
        slot.occlusion = createImage(half, kLuminanceFormat,
                                     vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled);
        if (!*slot.focusBuffer) {
            auto readback = util::vulkan::createBuffer(
                device_, sizeof(float) * 25, vk::BufferUsageFlagBits::eTransferDst,
                vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
            slot.focusMemory = std::move(readback.memory);
            slot.focusBuffer = std::move(readback.buffer);
            slot.focusMapped = slot.focusMemory.mapMemory(0, sizeof(float) * 25);
        }

        // Halve until a level would drop under 4 texels on its short side.
        vk::Extent2D size = extent;
        for (uint32_t level = 0; level < kMaxBloomLevels; ++level) {
            size = vk::Extent2D{std::max(1u, size.width / 2), std::max(1u, size.height / 2)};
            if (std::min(size.width, size.height) < 4 && !slot.bloom.empty())
                break;
            slot.bloom.push_back(createImage(size, kBloomFormat,
                                             vk::ImageUsageFlagBits::eColorAttachment |
                                             vk::ImageUsageFlagBits::eSampled));
        }

        if (canMeasureLuminance_ && !*slot.luminance.image) {
            slot.luminanceMips = static_cast<uint32_t>(std::log2(kLuminanceSize)) + 1;
            slot.luminance = createImage({kLuminanceSize, kLuminanceSize}, kLuminanceFormat,
                                         vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled |
                                         vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst,
                                         slot.luminanceMips);
            auto readback = util::vulkan::createBuffer(
                device_, sizeof(uint16_t), vk::BufferUsageFlagBits::eTransferDst,
                vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
            slot.readbackMemory = std::move(readback.memory);
            slot.readbackBuffer = std::move(readback.buffer);
            slot.readbackMapped = slot.readbackMemory.mapMemory(0, sizeof(uint16_t));
        }

        // The tonemap reads the scene and bloom level 0.
        const vk::DescriptorSetLayout tonemapLayout = *tonemapLayout_;
        auto sets = device_.getDevice().allocateDescriptorSets(vk::DescriptorSetAllocateInfo{
            .descriptorPool = *pool_, .descriptorSetCount = 1, .pSetLayouts = &tonemapLayout,
        });
        slot.tonemapSet = std::move(sets.front());
        const std::array images{
            vk::DescriptorImageInfo{.sampler = *sampler_, .imageView = *slot.scene.view,
                                    .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
            vk::DescriptorImageInfo{.sampler = *sampler_, .imageView = *slot.bloom.front().view,
                                    .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
        };
        const std::array writes{
            vk::WriteDescriptorSet{.dstSet = *slot.tonemapSet, .dstBinding = 0, .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &images[0]},
            vk::WriteDescriptorSet{.dstSet = *slot.tonemapSet, .dstBinding = 1, .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &images[1]},
        };
        device_.getDevice().updateDescriptorSets(writes, {});

        slot.luminanceSet = singleImageSet(*slot.scene.view);
        for (std::size_t level = 0; level < slot.bloom.size(); ++level)
            slot.downSets.push_back(singleImageSet(level == 0 ? *slot.scene.view : *slot.bloom[level - 1].view));
        for (std::size_t level = 0; level + 1 < slot.bloom.size(); ++level)
            slot.upSets.push_back(singleImageSet(*slot.bloom[level + 1].view));
    }

    void PostProcess::readLuminance(Slot &slot, const PostProcessSettings &settings) {
        const auto now = std::chrono::steady_clock::now();
        const float dt = lastAdaptation_.time_since_epoch().count() == 0
            ? 0.0f
            : std::min(std::chrono::duration<float>(now - lastAdaptation_).count(), 0.25f);
        lastAdaptation_ = now;

        const float compensation = std::exp2(settings.exposureCompensation);
        if (!settings.autoExposure || !canMeasureLuminance_) {
            exposure_ = std::max(settings.exposure, 0.0f) * compensation;
            adaptedLog2Luminance_.reset();
            slot.readbackPending = false;
            return;
        }
        if (slot.readbackPending) {
            uint16_t half{};
            std::memcpy(&half, slot.readbackMapped, sizeof(half));
            // The meter averages luminance to the power 0.75 (luminance.frag).
            const float power = glm::unpackHalf1x16(half);
            if (std::isfinite(power)) {
                const float measured = std::log2(std::max(power, 1.0e-3f)) / 0.75f;
                if (!adaptedLog2Luminance_)
                    adaptedLog2Luminance_ = measured;
                // Real eyes protect against a sudden brightness fast (the
                // squint when the scene gets brighter than the eye is set
                // for) and dark-adapt slowly. Brightening uses several times
                // the base rate, darkening a fraction of it, so turning toward
                // the sun dims hard at once and turning into shade recovers
                // over a second or two.
                constexpr float kBrightenFactor = 3.0f;
                constexpr float kDarkenFactor = 0.35f;
                const bool brightening = measured > *adaptedLog2Luminance_;
                const float rate = std::max(settings.adaptationRate, 0.0f) *
                                   (brightening ? kBrightenFactor : kDarkenFactor);
                const float blend = 1.0f - std::exp(-rate * dt);
                *adaptedLog2Luminance_ += (measured - *adaptedLog2Luminance_) * blend;
            }
        }
        // Expose what the eye is adapted to to a little over middle grey: that
        // mean leans to the bright parts of the picture.
        const float adapted = adaptedLog2Luminance_ ? std::exp2(*adaptedLog2Luminance_) : kAdaptedGrey;
        const float lower = std::max(settings.minExposure, 1.0e-6f);
        const float upper = std::max(settings.maxExposure, lower);
        const float wanted = kAdaptedGrey / std::max(adapted, 1.0e-6f);
        // In dim light an eye makes up for only part of the darkness, less the
        // darker it is: a night stays a night. It never stops answering to more
        // or less light, as a mere upper limit would have it do.
        const float dim = wanted / kDimFrom;
        exposure_ = std::clamp(wanted * std::pow(1.0f + dim * dim, -0.2f), lower, upper) * compensation;
    }

    void PostProcess::prepare(const uint32_t slotIndex, const vk::Extent2D extent,
                              const PostProcessSettings &settings, const vk::ImageView depthView,
                              const vk::Image depthImage, const vk::Extent2D outputExtent) {
        Slot &slot = slots_[slotIndex % kSlots];
        // The slot's fence has signalled: its readbacks are complete.
        readLuminance(slot, settings);
        readFocus(slot);
        slot.depthImage = depthImage;
        if (!*slot.tonemapSet || slot.extent != extent)
            rebuildSlot(slot, extent);
        if (settings.antiAliasing != AntiAliasing::None)
            prepareAntiAliasing(extent, outputExtent, settings.antiAliasing == AntiAliasing::TAA);
        // The depth buffer is remade on resize: point the sets at this one.
        if (slot.depthView != depthView) {
            slot.depthView = depthView;
            writeCinematicSets(slot);
        } else if (*slot.ldr.image && !*slot.aaSet[0]) {
            writeAaSets(slot);
        }
    }

    void PostProcess::readFocus(Slot &slot) {
        if (!slot.focusPending)
            return;
        slot.focusPending = false;
        std::array<float, 25> depths{};
        std::memcpy(depths.data(), slot.focusMapped, sizeof(depths));
        // The nearer part of what is at the centre: a blade or branch right
        // in front takes the focus over the distance behind it.
        std::vector<float> distances;
        for (const float d : depths)
            if (std::isfinite(d) && d < 1.0f) {
                const float denominator = d + slot.focusLens.x;
                if (denominator < -1.0e-7f)
                    distances.push_back(slot.focusLens.y / denominator);
            }
        float target = 1000.0f;
        if (!distances.empty()) {
            std::sort(distances.begin(), distances.end());
            target = distances[distances.size() / 3];
        }
        target = std::clamp(target, 0.1f, 1000.0f);
        const auto now = std::chrono::steady_clock::now();
        const float dt = lastFocus_.time_since_epoch().count() == 0
            ? 1.0f : std::min(std::chrono::duration<float>(now - lastFocus_).count(), 0.25f);
        lastFocus_ = now;
        // Eased in log distance: as quick from 1 to 2 m as from 50 to 100 m.
        const float blend = 1.0f - std::exp(-4.0f * dt);
        focus_ = std::exp(std::log(focus_) + (std::log(target) - std::log(focus_)) * blend);
    }

    void PostProcess::recordAmbientOcclusion(vk::raii::CommandBuffer &commandBuffer, const uint32_t slotIndex,
                                             const RenderFrame &frame) {
        Slot &slot = slots_[slotIndex % kSlots];
        const PostProcessSettings &settings = frame.post;
        if (settings.ambientOcclusion <= 0.0f || !*slot.gtaoSet)
            return;
        CinematicConstants constants;
        constants.reprojection = glm::inverse(frame.camera.projection);
        constants.sun = {0.0f, 0.0f, 0.0f,
                         static_cast<float>(slot.extent.width) / static_cast<float>(std::max(slot.extent.height, 1u))};
        constants.lens = {frame.camera.projection[2][2], frame.camera.projection[3][2], frame.camera.projection[1][1], 0.0f};
        constants.amounts = {std::clamp(settings.aoRadius, 0.05f, 10.0f), std::clamp(settings.ambientOcclusion, 0.0f, 2.0f),
                             0.0f, 0.0f};
        constants.extra = {0.0f, 0.0f, 1.0f / static_cast<float>(slot.extent.width),
                           1.0f / static_cast<float>(slot.extent.height)};

        barrier(commandBuffer, *slot.occlusion.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal,
                vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead,
                vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite);
        cinematicPass(commandBuffer, gtaoPipeline_, slot.gtaoSet, slot.occlusion, vk::AttachmentLoadOp::eDontCare, constants);
        barrier(commandBuffer, *slot.occlusion.image, vk::ImageLayout::eColorAttachmentOptimal,
                vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite,
                vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead);
        barrier(commandBuffer, *slot.ambient.image, vk::ImageLayout::eColorAttachmentOptimal,
                vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite,
                vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead);
        // The opaque pass's writes, then this pass blends onto them.
        barrier(commandBuffer, *slot.scene.image, vk::ImageLayout::eColorAttachmentOptimal,
                vk::ImageLayout::eColorAttachmentOptimal,
                vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite,
                vk::PipelineStageFlagBits::eColorAttachmentOutput,
                vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite);
        cinematicPass(commandBuffer, aoApplyPipeline_, slot.aoApplySet, slot.scene, vk::AttachmentLoadOp::eLoad, constants);
    }

    void PostProcess::recordReflections(vk::raii::CommandBuffer &commandBuffer, const uint32_t slotIndex,
                                        const RenderFrame &frame, const vk::ImageView skyMap,
                                        const vk::Sampler skySampler) {
        Slot &slot = slots_[slotIndex % kSlots];
        if (frame.post.reflections <= 0.0f || !*slot.reflectionSet || !slot.depthView)
            return;

        // The rays are cast at half resolution, reading the scene as lit so
        // far, and added onto it by a second pass.
        barrier(commandBuffer, *slot.scene.image, vk::ImageLayout::eColorAttachmentOptimal,
                vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite,
                vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead);
        barrier(commandBuffer, *slot.halfA.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal,
                vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead,
                vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite);
        barrier(commandBuffer, *slot.surface.image, vk::ImageLayout::eColorAttachmentOptimal,
                vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite,
                vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead);

        // This slot's fence has signalled (prepare ran), so its sets are free
        // to rewrite: the depth may have been remade since last time.
        const auto write = [&](const vk::raii::DescriptorSet &set, const vk::ImageView primary) {
            const std::array images{
                vk::DescriptorImageInfo{*sampler_, primary, vk::ImageLayout::eShaderReadOnlyOptimal},
                vk::DescriptorImageInfo{*depthSampler_, slot.depthView, vk::ImageLayout::eDepthStencilReadOnlyOptimal},
                vk::DescriptorImageInfo{*depthSampler_, *slot.surface.view, vk::ImageLayout::eShaderReadOnlyOptimal},
                vk::DescriptorImageInfo{skySampler, skyMap, vk::ImageLayout::eShaderReadOnlyOptimal},
            };
            std::array<vk::WriteDescriptorSet, images.size()> writes{};
            for (uint32_t binding = 0; binding < images.size(); ++binding)
                writes[binding] = vk::WriteDescriptorSet{
                    .dstSet = *set, .dstBinding = binding, .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &images[binding]};
            device_.getDevice().updateDescriptorSets(writes, {});
        };
        write(slot.reflectionSet, *slot.scene.view);
        write(slot.reflectionApplySet, *slot.halfA.view);

        const glm::mat4 &projection = frame.camera.projection;
        const glm::mat3 viewToWorld = glm::transpose(glm::mat3{frame.camera.view});
        ReflectionConstants constants;
        constants.projection = {projection[0][0], projection[1][1], projection[2][2], projection[3][2]};
        constants.viewToWorld0 = glm::vec4{viewToWorld[0], 0.0f};
        constants.viewToWorld1 = glm::vec4{viewToWorld[1], 0.0f};
        constants.viewToWorld2 = glm::vec4{viewToWorld[2], 0.0f};
        reflectionFrame_ = std::fmod(reflectionFrame_ + 1.0f, 64.0f);
        constants.params = {1.0f / static_cast<float>(slot.extent.width), 1.0f / static_cast<float>(slot.extent.height),
                            reflectionFrame_, frame.sky.enabled ? std::max(frame.sky.ambientIntensity, 0.0f) : 0.0f};
        constants.params2 = {std::clamp(frame.post.reflections, 0.0f, 2.0f), 80.0f, projection[2][0], projection[2][1]};

        const auto pass = [&](const vk::raii::Pipeline &pipeline, const vk::raii::DescriptorSet &set, const Image &target,
                              const vk::AttachmentLoadOp load) {
            beginColorPass(commandBuffer, *target.view, target.extent, load);
            commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *pipeline);
            commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *reflectionPipelineLayout_, 0, *set, {});
            commandBuffer.pushConstants<ReflectionConstants>(*reflectionPipelineLayout_,
                                                             vk::ShaderStageFlagBits::eFragment, 0, constants);
            commandBuffer.draw(3, 1, 0, 0);
            commandBuffer.endRendering();
        };
        pass(reflectionPipeline_, slot.reflectionSet, slot.halfA, vk::AttachmentLoadOp::eDontCare);
        barrier(commandBuffer, *slot.halfA.image, vk::ImageLayout::eColorAttachmentOptimal,
                vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite,
                vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead);
        barrier(commandBuffer, *slot.scene.image, vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::ImageLayout::eColorAttachmentOptimal,
                vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead,
                vk::PipelineStageFlagBits::eColorAttachmentOutput,
                vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite);
        pass(reflectionApplyPipeline_, slot.reflectionApplySet, slot.scene, vk::AttachmentLoadOp::eLoad);
    }

    vk::raii::DescriptorSet PostProcess::cinematicSet(const vk::ImageView primary, const vk::ImageView depth,
                                                      const vk::ImageView secondary, const vk::ImageView velocity) const {
        const vk::DescriptorSetLayout layout = *cinematicLayout_;
        auto sets = device_.getDevice().allocateDescriptorSets(vk::DescriptorSetAllocateInfo{
            .descriptorPool = *cinematicPool_, .descriptorSetCount = 1, .pSetLayouts = &layout,
        });
        const std::array images{
            vk::DescriptorImageInfo{.sampler = *sampler_, .imageView = primary,
                                    .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
            vk::DescriptorImageInfo{.sampler = *depthSampler_, .imageView = depth,
                                    .imageLayout = vk::ImageLayout::eDepthStencilReadOnlyOptimal},
            vk::DescriptorImageInfo{.sampler = *sampler_, .imageView = secondary,
                                    .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
            // Nearest: motion must not blend with the cleared background.
            vk::DescriptorImageInfo{.sampler = *depthSampler_, .imageView = velocity ? velocity : primary,
                                    .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
        };
        std::array<vk::WriteDescriptorSet, 4> writes{};
        for (uint32_t binding = 0; binding < 4; ++binding)
            writes[binding] = vk::WriteDescriptorSet{
                .dstSet = *sets.front(), .dstBinding = binding, .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &images[binding]};
        device_.getDevice().updateDescriptorSets(writes, {});
        return std::move(sets.front());
    }

    void PostProcess::writeCinematicSets(Slot &slot) {
        slot.raysMaskSet = nullptr;
        slot.raysBlurSet = nullptr;
        slot.raysApplySet = nullptr;
        slot.cocSet = nullptr;
        slot.bokehSet = nullptr;
        slot.dofApplySet = nullptr;
        slot.motionSet = nullptr;
        slot.gtaoSet = nullptr;
        slot.aoApplySet = nullptr;
        if (!slot.depthView)
            return;
        const vk::ImageView depth = slot.depthView;
        // Rays: mask downsamples the full-res scene into the quarter-res
        // raysA, the radial blur reads raysA into raysB, and apply reads
        // raysB (bilinearly upsampled) additively onto the scene.
        slot.raysMaskSet = cinematicSet(*slot.scene.view, depth, *slot.scene.view);
        slot.raysBlurSet = cinematicSet(*slot.raysA.view, depth, *slot.raysA.view);
        slot.raysApplySet = cinematicSet(*slot.raysB.view, depth, *slot.raysB.view);
        slot.cocSet = cinematicSet(*slot.scene.view, depth, *slot.scene.view);
        slot.bokehSet = cinematicSet(*slot.halfA.view, depth, *slot.halfA.view);
        slot.dofApplySet = cinematicSet(*slot.scene.view, depth, *slot.halfB.view);
        slot.motionSet = cinematicSet(*slot.work.view, depth, *slot.motionTiles.view, *slot.velocity.view);
        slot.gtaoSet = cinematicSet(*slot.scene.view, depth, *slot.scene.view);
        slot.aoApplySet = cinematicSet(*slot.occlusion.view, depth, *slot.ambient.view);
        writeAaSets(slot);
    }

    void PostProcess::writeAaSets(Slot &slot) {
        slot.aaSet = {vk::raii::DescriptorSet{nullptr}, vk::raii::DescriptorSet{nullptr}};
        if (!slot.depthView || !*slot.ldr.image || !*history_[0].image)
            return;
        for (uint32_t parity = 0; parity < 2; ++parity)
            slot.aaSet[parity] = cinematicSet(*slot.ldr.view, slot.depthView, *history_[1 - parity].view,
                                              *slot.velocity.view);
    }

    namespace {
        // Tone mapping needs no more pixels than the scene has.
        vk::Extent2D ldrExtent(const vk::Extent2D scene, const vk::Extent2D output) {
            return {std::min(scene.width, output.width), std::min(scene.height, output.height)};
        }

        // A scaled-up scene is accumulated at up to 1.5 times its size each
        // way: jitter fills in detail to about there, and a 4K resolve costs
        // several times as much. The last pass stretches it over the output.
        vk::Extent2D resolveExtent(const vk::Extent2D scene, const vk::Extent2D output) {
            const auto side = [](const uint32_t from, const uint32_t to) {
                return from >= to ? to : std::min(from + from / 2, to);
            };
            return {side(scene.width, output.width), side(scene.height, output.height)};
        }
    }

    void PostProcess::prepareAntiAliasing(const vk::Extent2D sceneExtent, const vk::Extent2D outputExtent,
                                          const bool temporal) {
        if (outputExtent.width == 0 || outputExtent.height == 0)
            return;
        const vk::Extent2D ldr = ldrExtent(sceneExtent, outputExtent);
        // Without a history the images of one are only there to fill the set.
        const vk::Extent2D resolve = temporal ? resolveExtent(sceneExtent, outputExtent) : vk::Extent2D{1, 1};
        if (aaTemporal_ == temporal && historyExtent_ == resolve && *history_[0].image && *slots_[0].ldr.image && slots_[0].ldr.extent == ldr)
            return;
        // Both slots' sets reference these images, and the other slot may
        // still be rendering: idle, then rebuild everything that shares them.
        device_.getDevice().waitIdle();
        constexpr vk::Format format = RenderPipeline::kSceneColorFormat;
        constexpr vk::ImageUsageFlags usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled;
        presentSet_ = {vk::raii::DescriptorSet{nullptr}, vk::raii::DescriptorSet{nullptr}};
        for (Slot &slot : slots_)
            slot.aaSet = {vk::raii::DescriptorSet{nullptr}, vk::raii::DescriptorSet{nullptr}};
        for (Slot &slot : slots_)
            slot.ldr = createImage(ldr, temporal ? format : fxaaFormat(outputFormat_), usage);
        for (Image &image : history_)
            image = createImage(resolve, format, usage);
        for (uint32_t parity = 0; parity < 2; ++parity)
            presentSet_[parity] = singleImageSet(*history_[parity].view);
        historyExtent_ = resolve;
        aaTemporal_ = temporal;
        historyPrimed_ = {false, false};
        historyValid_ = false;
        aaPreviousViewProjection_.reset();
        for (Slot &slot : slots_)
            writeAaSets(slot);
    }

    void PostProcess::cinematicPass(vk::raii::CommandBuffer &commandBuffer, const vk::raii::Pipeline &pipeline,
                                    const vk::raii::DescriptorSet &set, const Image &target,
                                    const vk::AttachmentLoadOp load, const CinematicConstants &constants) {
        beginColorPass(commandBuffer, *target.view, target.extent, load);
        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *pipeline);
        commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *cinematicPipelineLayout_, 0, *set, {});
        commandBuffer.pushConstants<CinematicConstants>(*cinematicPipelineLayout_, vk::ShaderStageFlagBits::eFragment,
                                                        0, constants);
        commandBuffer.draw(3, 1, 0, 0);
        commandBuffer.endRendering();
    }

    // Leaves the scene image in COLOR_ATTACHMENT_OPTIMAL, as it found it.
    void PostProcess::recordCinematic(vk::raii::CommandBuffer &commandBuffer, Slot &slot, const RenderFrame &frame) {
        const PostProcessSettings &settings = frame.post;
        const glm::mat4 viewProjection = frame.projectionUnjittered * frame.camera.view;
        const std::optional<glm::mat4> previous = previousViewProjection_;
        previousViewProjection_ = viewProjection;
        if (!*slot.motionSet)
            return;

        CinematicConstants constants;
        const float aspect = static_cast<float>(slot.extent.width) / static_cast<float>(std::max(slot.extent.height, 1u));
        // The sun's place on screen, and how much of it shows.
        float sunVisible = 0.0f;
        glm::vec2 sunUv{0.5f};
        if (frame.sky.enabled) {
            const glm::vec3 sun = glm::normalize(frame.sky.sunDirection);
            const glm::vec4 clip = viewProjection * glm::vec4{sun, 0.0f};
            if (clip.w > 1.0e-4f) {
                const glm::vec2 ndc = glm::vec2{clip} / clip.w;
                sunUv = {ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f};
                const glm::vec2 outside = glm::max(glm::abs(sunUv - 0.5f) - 0.5f, glm::vec2{0.0f});
                const float offScreen = std::max(outside.x, outside.y);
                const float onScreen = 1.0f - std::clamp(offScreen / 0.45f, 0.0f, 1.0f);
                const float aboveHorizon = std::clamp((sun.y + 0.02f) / 0.08f, 0.0f, 1.0f);
                // Also strongest looking toward the sun.
                const glm::vec3 forward = -glm::vec3{glm::inverse(frame.camera.view)[2]};
                const float facing = std::clamp(glm::dot(forward, sun) * 1.5f, 0.0f, 1.0f);
                sunVisible = onScreen * aboveHorizon * facing;
            }
        }
        constants.sun = {sunUv, sunVisible, aspect};
        const bool dofOn = settings.nearBlur > 0.0f || settings.farBlur > 0.0f;
        const bool autoFocus = settings.autoFocus && dofOn && canReadDepth_ && slot.depthImage;
        const float focusDistance = autoFocus ? focus_ : std::max(settings.focusDistance, 0.01f);
        constants.lens = {frame.camera.projection[2][2], frame.camera.projection[3][2],
                          focusDistance, std::max(settings.inFocusRadius, 0.0f)};
        constants.amounts = {std::clamp(settings.nearBlur, 0.0f, 1.0f), std::clamp(settings.farBlur, 0.0f, 1.0f),
                             std::clamp(settings.maxBlur, 0.0f, 0.05f), std::clamp(settings.motionBlur, 0.0f, 1.0f)};
        constants.extra = {std::max(settings.sunRays, 0.0f), std::clamp(settings.sunRayLength, 0.0f, 1.0f),
                           1.0f / static_cast<float>(slot.extent.width), 1.0f / static_cast<float>(slot.extent.height)};
        if (previous)
            constants.reprojection = *previous * glm::inverse(viewProjection);

        // A static camera produces no screen motion, so the full-res gather
        // is pure cost: reproject a handful of mid-depth clip points through
        // the same matrix the shader uses and skip the blur when the largest
        // displacement stays under a pixel. The per-pixel early-out in the
        // shader still guards the sub-threshold case; this spares the whole
        // pass in the common idle-camera frame.
        bool cameraStill = false;
        if (previous) {
            const float height = static_cast<float>(std::max(slot.extent.height, 1u));
            const glm::vec3 probes[5]{{-1.0f, -1.0f, 0.5f}, {1.0f, -1.0f, 0.5f},
                                      {-1.0f, 1.0f, 0.5f}, {1.0f, 1.0f, 0.5f}, {0.0f, 0.0f, 0.5f}};
            float maxPixels = 0.0f;
            for (const glm::vec3 &probe : probes) {
                const glm::vec4 prev = constants.reprojection * glm::vec4{probe, 1.0f};
                if (prev.w <= 1.0e-5f) {
                    maxPixels = std::numeric_limits<float>::max();
                    break;
                }
                // ndc delta -> uv delta (x0.5) -> pixels of height.
                const glm::vec2 delta = (glm::vec2{prev} / prev.w - glm::vec2{probe}) * 0.5f;
                maxPixels = std::max(maxPixels, glm::length(delta) * height);
            }
            cameraStill = maxPixels < 0.5f;
        }

        const bool rays = settings.sunRays > 0.0f && sunVisible > 0.0f;
        const bool dof = settings.nearBlur > 0.0f || settings.farBlur > 0.0f;
        const bool motion = settings.motionBlur > 0.0f && previous.has_value() && (!cameraStill || partsMoved_);
        if (!rays && !dof && !motion)
            return;

        const auto toRead = [&](const Image &image, const vk::ImageLayout from) {
            barrier(commandBuffer, *image.image, from, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eTransfer,
                    vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eTransferWrite,
                    vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead);
        };
        const auto toTarget = [&](const Image &image, const vk::ImageLayout from) {
            barrier(commandBuffer, *image.image, from, vk::ImageLayout::eColorAttachmentOptimal,
                    vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eColorAttachmentOutput,
                    vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eColorAttachmentWrite,
                    vk::PipelineStageFlagBits::eColorAttachmentOutput,
                    vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite);
        };

        toRead(slot.scene, vk::ImageLayout::eColorAttachmentOptimal);
        if (rays) {
            toTarget(slot.raysA, vk::ImageLayout::eUndefined);
            cinematicPass(commandBuffer, raysMaskPipeline_, slot.raysMaskSet, slot.raysA, vk::AttachmentLoadOp::eDontCare, constants);
            toRead(slot.raysA, vk::ImageLayout::eColorAttachmentOptimal);
            toTarget(slot.raysB, vk::ImageLayout::eUndefined);
            cinematicPass(commandBuffer, raysBlurPipeline_, slot.raysBlurSet, slot.raysB, vk::AttachmentLoadOp::eDontCare, constants);
            toRead(slot.raysB, vk::ImageLayout::eColorAttachmentOptimal);
            toTarget(slot.scene, vk::ImageLayout::eShaderReadOnlyOptimal);
            cinematicPass(commandBuffer, raysApplyPipeline_, slot.raysApplySet, slot.scene, vk::AttachmentLoadOp::eLoad, constants);
            if (!dof && !motion)
                return;
            toRead(slot.scene, vk::ImageLayout::eColorAttachmentOptimal);
        }
        if (dof) {
            toTarget(slot.halfA, vk::ImageLayout::eUndefined);
            cinematicPass(commandBuffer, cocPipeline_, slot.cocSet, slot.halfA, vk::AttachmentLoadOp::eDontCare, constants);
            toRead(slot.halfA, vk::ImageLayout::eColorAttachmentOptimal);
            toTarget(slot.halfB, vk::ImageLayout::eUndefined);
            cinematicPass(commandBuffer, bokehPipeline_, slot.bokehSet, slot.halfB, vk::AttachmentLoadOp::eDontCare, constants);
            toRead(slot.halfB, vk::ImageLayout::eColorAttachmentOptimal);
            toTarget(slot.work, vk::ImageLayout::eUndefined);
            cinematicPass(commandBuffer, dofApplyPipeline_, slot.dofApplySet, slot.work, vk::AttachmentLoadOp::eDontCare, constants);
            toRead(slot.work, vk::ImageLayout::eColorAttachmentOptimal);
        } else {
            // Motion blur reads a copy and writes the scene image.
            barrier(commandBuffer, *slot.scene.image, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::ImageLayout::eTransferSrcOptimal,
                    vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead,
                    vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferRead);
            barrier(commandBuffer, *slot.work.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                    vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead,
                    vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite);
            const vk::ImageCopy region{
                .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .extent = {slot.extent.width, slot.extent.height, 1},
            };
            commandBuffer.copyImage(*slot.scene.image, vk::ImageLayout::eTransferSrcOptimal, *slot.work.image,
                                    vk::ImageLayout::eTransferDstOptimal, region);
            toRead(slot.work, vk::ImageLayout::eTransferDstOptimal);
            barrier(commandBuffer, *slot.scene.image, vk::ImageLayout::eTransferSrcOptimal,
                    vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferRead,
                    vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead);
        }
        // work -> scene, blurred by the camera's motion (a copy without it).
        if (!motion)
            constants.amounts.w = 0.0f;
        // The set the tiles are drawn with names them too, unread by that
        // shader: velocity is all it samples.
        toTarget(slot.motionTiles, vk::ImageLayout::eUndefined);
        cinematicPass(commandBuffer, motionTilesPipeline_, slot.motionSet, slot.motionTiles,
                      vk::AttachmentLoadOp::eDontCare, constants);
        toRead(slot.motionTiles, vk::ImageLayout::eColorAttachmentOptimal);
        toTarget(slot.scene, vk::ImageLayout::eShaderReadOnlyOptimal);
        cinematicPass(commandBuffer, motionPipeline_, slot.motionSet, slot.scene, vk::AttachmentLoadOp::eDontCare, constants);
    }

    void PostProcess::record(vk::raii::CommandBuffer &commandBuffer, const uint32_t slotIndex,
                             const vk::Image output, const vk::ImageView outputView, const vk::Extent2D extent,
                             const RenderFrame &frame) {
        Slot &slot = slots_[slotIndex % kSlots];
        const PostProcessSettings &settings = frame.post;
        recordCinematic(commandBuffer, slot, frame);
        gpu_markers::mark(commandBuffer, "rays/dof/mblur");
        // After every pass that samples the depth in its read-only layout.
        const bool dofOn = settings.nearBlur > 0.0f || settings.farBlur > 0.0f;
        const bool autoFocus = settings.autoFocus && dofOn && canReadDepth_ && slot.depthImage && slot.depthView;
        if (autoFocus) {
            // A 5x5 block of depth at the centre, read next time this slot
            // comes round. The next frame's clear waits for this copy.
            barrier(commandBuffer, slot.depthImage, vk::ImageLayout::eDepthStencilReadOnlyOptimal,
                    vk::ImageLayout::eTransferSrcOptimal,
                    vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eLateFragmentTests,
                    vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eDepthStencilAttachmentRead,
                    vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferRead, 0, 1,
                    vk::ImageAspectFlagBits::eDepth);
            const vk::BufferImageCopy copy{
                .bufferOffset = 0, .bufferRowLength = 0, .bufferImageHeight = 0,
                .imageSubresource = {vk::ImageAspectFlagBits::eDepth, 0, 0, 1},
                .imageOffset = {static_cast<int32_t>(slot.extent.width / 2) - 2, static_cast<int32_t>(slot.extent.height / 2) - 2, 0},
                .imageExtent = {5, 5, 1},
            };
            commandBuffer.copyImageToBuffer(slot.depthImage, vk::ImageLayout::eTransferSrcOptimal, *slot.focusBuffer, copy);
            // The temporal resolve samples it after this.
            barrier(commandBuffer, slot.depthImage, vk::ImageLayout::eTransferSrcOptimal,
                    vk::ImageLayout::eDepthStencilReadOnlyOptimal,
                    vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eNone,
                    vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead, 0, 1,
                    vk::ImageAspectFlagBits::eDepth);
            const vk::BufferMemoryBarrier hostRead{
                .srcAccessMask = vk::AccessFlagBits::eTransferWrite, .dstAccessMask = vk::AccessFlagBits::eHostRead,
                .srcQueueFamilyIndex = vk::QueueFamilyIgnored, .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
                .buffer = *slot.focusBuffer, .offset = 0, .size = vk::WholeSize,
            };
            commandBuffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost,
                                          vk::DependencyFlags{}, nullptr, hostRead, nullptr);
            slot.focusPending = true;
            slot.focusLens = {frame.camera.projection[2][2], frame.camera.projection[3][2]};
        }

        // Scene writes -> sampled by every pass below.
        barrier(commandBuffer, *slot.scene.image, vk::ImageLayout::eColorAttachmentOptimal,
                vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite,
                vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead);

        // ---- Bloom: down the chain, then tent-upsample back up, mixing the levels.
        const bool bloom = settings.bloomIntensity > 0.0f;
        const auto toBloomTarget = [&](Image &target) {
            barrier(commandBuffer, *target.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal,
                    vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eNone,
                    vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite);
        };
        const auto toBloomRead = [&](Image &target) {
            barrier(commandBuffer, *target.image, vk::ImageLayout::eColorAttachmentOptimal,
                    vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite,
                    vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead);
        };
        if (!bloom) {
            // Bloom off: the tonemap samples only bloom[0] and scales it by 0,
            // so one black level is enough. Clearing just that level, instead
            // of running an empty clear pass (and two barriers) for every level
            // of the chain, spares a handful of passes whenever bloom is off.
            Image &target = slot.bloom.front();
            toBloomTarget(target);
            beginColorPass(commandBuffer, *target.view, target.extent, vk::AttachmentLoadOp::eClear);
            commandBuffer.endRendering();
            toBloomRead(target);
        }
        for (std::size_t level = 0; bloom && level < slot.bloom.size(); ++level) {
            Image &target = slot.bloom[level];
            toBloomTarget(target);
            beginColorPass(commandBuffer, *target.view, target.extent, vk::AttachmentLoadOp::eDontCare);
            const vk::Extent2D source = level == 0 ? slot.extent : slot.bloom[level - 1].extent;
            const glm::vec4 params{1.0f / static_cast<float>(source.width), 1.0f / static_cast<float>(source.height),
                                   level == 0 ? 1.0f : 0.0f, level == 0 ? exposure_ : 0.0f};
            commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *downPipeline_);
            commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *singlePipelineLayout_, 0,
                                             *slot.downSets[level], {});
            commandBuffer.pushConstants<glm::vec4>(*singlePipelineLayout_, vk::ShaderStageFlagBits::eFragment, 0, params);
            commandBuffer.draw(3, 1, 0, 0);
            commandBuffer.endRendering();
            toBloomRead(target);
        }
        if (bloom) {
            const float aspect = static_cast<float>(slot.extent.width) / static_cast<float>(slot.extent.height);
            const float radius = std::max(settings.bloomRadius, 0.0f);
            for (std::size_t level = slot.bloom.size() - 1; level-- > 0;) {
                Image &target = slot.bloom[level];
                barrier(commandBuffer, *target.image, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::ImageLayout::eColorAttachmentOptimal,
                        vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead,
                        vk::PipelineStageFlagBits::eColorAttachmentOutput,
                        vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite);
                beginColorPass(commandBuffer, *target.view, target.extent, vk::AttachmentLoadOp::eLoad);
                commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *upPipeline_);
                commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *singlePipelineLayout_, 0,
                                                 *slot.upSets[level], {});
                commandBuffer.pushConstants<glm::vec4>(*singlePipelineLayout_, vk::ShaderStageFlagBits::eFragment, 0,
                                                       glm::vec4{radius / aspect, radius, kBloomSpread, 0.0f});
                commandBuffer.draw(3, 1, 0, 0);
                commandBuffer.endRendering();
                barrier(commandBuffer, *target.image, vk::ImageLayout::eColorAttachmentOptimal,
                        vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite,
                        vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead);
            }
        }

        gpu_markers::mark(commandBuffer, "bloom");
        // ---- Auto exposure: luminance, averaged to 1x1 by blits, copied
        // to a host buffer that prepare() reads once this slot comes round.
        if (settings.autoExposure && canMeasureLuminance_) {
            const uint32_t mips = slot.luminanceMips;
            barrier(commandBuffer, *slot.luminance.image, vk::ImageLayout::eUndefined,
                    vk::ImageLayout::eColorAttachmentOptimal,
                    vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eNone,
                    vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite);
            beginColorPass(commandBuffer, *slot.luminance.view, slot.luminance.extent, vk::AttachmentLoadOp::eDontCare);
            commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *luminancePipeline_);
            commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *singlePipelineLayout_, 0,
                                             *slot.luminanceSet, {});
            // One bulb in a dark room must not black out the room: a point
            // counts for no more than this many times what the eye is set for.
            const float most = adaptedLog2Luminance_ ? kMeterMost * std::exp2(*adaptedLog2Luminance_) : 65000.0f;
            constexpr float texel = 1.0f / static_cast<float>(kLuminanceSize);
            commandBuffer.pushConstants<glm::vec4>(*singlePipelineLayout_, vk::ShaderStageFlagBits::eFragment, 0,
                                                   glm::vec4{texel, texel, most, 0.0f});
            commandBuffer.draw(3, 1, 0, 0);
            commandBuffer.endRendering();
            barrier(commandBuffer, *slot.luminance.image, vk::ImageLayout::eColorAttachmentOptimal,
                    vk::ImageLayout::eTransferSrcOptimal,
                    vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite,
                    vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferRead);
            int32_t size = static_cast<int32_t>(kLuminanceSize);
            for (uint32_t mip = 1; mip < mips; ++mip) {
                barrier(commandBuffer, *slot.luminance.image, vk::ImageLayout::eUndefined,
                        vk::ImageLayout::eTransferDstOptimal,
                        vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eNone,
                        vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite, mip);
                const int32_t next = std::max(size / 2, 1);
                const vk::ImageBlit region{
                    .srcSubresource = {vk::ImageAspectFlagBits::eColor, mip - 1, 0, 1},
                    .srcOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{size, size, 1}},
                    .dstSubresource = {vk::ImageAspectFlagBits::eColor, mip, 0, 1},
                    .dstOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{next, next, 1}},
                };
                commandBuffer.blitImage(*slot.luminance.image, vk::ImageLayout::eTransferSrcOptimal,
                                        *slot.luminance.image, vk::ImageLayout::eTransferDstOptimal,
                                        region, vk::Filter::eLinear);
                barrier(commandBuffer, *slot.luminance.image, vk::ImageLayout::eTransferDstOptimal,
                        vk::ImageLayout::eTransferSrcOptimal,
                        vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite,
                        vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferRead, mip);
                size = next;
            }
            const vk::BufferImageCopy copy{
                .bufferOffset = 0, .bufferRowLength = 0, .bufferImageHeight = 0,
                .imageSubresource = {vk::ImageAspectFlagBits::eColor, mips - 1, 0, 1},
                .imageOffset = {0, 0, 0}, .imageExtent = {1, 1, 1},
            };
            commandBuffer.copyImageToBuffer(*slot.luminance.image, vk::ImageLayout::eTransferSrcOptimal,
                                            *slot.readbackBuffer, copy);
            const vk::BufferMemoryBarrier hostRead{
                .srcAccessMask = vk::AccessFlagBits::eTransferWrite, .dstAccessMask = vk::AccessFlagBits::eHostRead,
                .srcQueueFamilyIndex = vk::QueueFamilyIgnored, .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
                .buffer = *slot.readbackBuffer, .offset = 0, .size = vk::WholeSize,
            };
            commandBuffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost,
                                          vk::DependencyFlags{}, nullptr, hostRead, nullptr);
            slot.readbackPending = true;
        }
        gpu_markers::mark(commandBuffer, "exposure");

        // ---- Exposure + ACES into the output image (through the
        // anti-aliasing resolve when it is on).
        const float bloomMix = bloom ? std::clamp(settings.bloomIntensity, 0.0f, 1.0f) : 0.0f;
        filmFrame_ = std::fmod(filmFrame_ + 1.0f, 4096.0f);
        const bool aaOn = settings.antiAliasing != AntiAliasing::None && *slot.ldr.image && *slot.aaSet[0] &&
                          *slot.aaSet[1] && slot.ldr.extent == ldrExtent(slot.extent, extent) &&
                          aaTemporal_ == (settings.antiAliasing == AntiAliasing::TAA) &&
                          (!aaTemporal_ || historyExtent_ == resolveExtent(slot.extent, extent));
        if (aaOn) {
            recordAntiAliasing(commandBuffer, slot, output, outputView, extent, frame, bloomMix);
            return;
        }
        // Without the resolve there is no history to continue from.
        historyValid_ = false;
        aaPreviousViewProjection_.reset();
        barrier(commandBuffer, output, vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal,
                vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader,
                vk::AccessFlagBits::eNone,
                vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite);
        beginColorPass(commandBuffer, outputView, extent, vk::AttachmentLoadOp::eDontCare);
        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *tonemapPipeline_);
        commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *tonemapPipelineLayout_, 0,
                                         *slot.tonemapSet, {});
        commandBuffer.pushConstants<TonemapConstants>(*tonemapPipelineLayout_, vk::ShaderStageFlagBits::eFragment, 0,
                                                      tonemapConstants(settings, bloomMix, true));
        commandBuffer.draw(3, 1, 0, 0);
        commandBuffer.endRendering();
    }

    PostProcess::TonemapConstants PostProcess::tonemapConstants(const PostProcessSettings &settings,
                                                                const float bloomMix, const bool finalPicture,
                                                                const bool encoded) const {
        // Grain goes on last: before the resolve it would be averaged away.
        return {.params = {exposure_, bloomMix, (finalPicture || encoded) && !isSrgb(outputFormat_) ? 1.0f : 0.0f,
                           finalPicture ? std::max(settings.filmGrain, 0.0f) : 0.0f},
                .film = {std::clamp(settings.filmStrength, 0.0f, 1.0f), settings.filmContrast,
                         settings.filmSaturation, settings.filmWarmth},
                .film2 = {filmFrame_, 0.0f, 0.0f, 0.0f}};
    }

    void PostProcess::recordAntiAliasing(vk::raii::CommandBuffer &commandBuffer, Slot &slot, const vk::Image output,
                                         const vk::ImageView outputView, const vk::Extent2D extent,
                                         const RenderFrame &frame, const float bloomMix) {
        const PostProcessSettings &settings = frame.post;
        const bool temporal = settings.antiAliasing == AntiAliasing::TAA;
        const uint32_t current = historyIndex_ & 1u;
        const uint32_t previous = current ^ 1u;

        // 1. Exposure + ACES, unencoded, into the slot's own image.
        barrier(commandBuffer, *slot.ldr.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal,
                vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eNone,
                vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite);
        beginColorPass(commandBuffer, *slot.ldr.view, slot.ldr.extent, vk::AttachmentLoadOp::eDontCare);
        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, temporal ? *tonemapLdrPipeline_ : *tonemapFxaaPipeline_);
        commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *tonemapPipelineLayout_, 0,
                                         *slot.tonemapSet, {});
        commandBuffer.pushConstants<TonemapConstants>(*tonemapPipelineLayout_, vk::ShaderStageFlagBits::eFragment, 0,
                                                      tonemapConstants(settings, bloomMix, false, !temporal));
        commandBuffer.draw(3, 1, 0, 0);
        commandBuffer.endRendering();
        barrier(commandBuffer, *slot.ldr.image, vk::ImageLayout::eColorAttachmentOptimal,
                vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite,
                vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead);

        // 2. Resolve: this frame + reprojected history -> history[current].
        // A history image never written yet is sampled by the shader's set
        // even when the flag says to ignore it, so give it a valid layout.
        if (!historyPrimed_[previous]) {
            barrier(commandBuffer, *history_[previous].image, vk::ImageLayout::eUndefined,
                    vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits::eTopOfPipe, vk::AccessFlagBits::eNone,
                    vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead);
            historyPrimed_[previous] = true;
        }
        if (!temporal) {
            // FXAA, stretched over the output and encoded for it.
            barrier(commandBuffer, output, vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal,
                    vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader,
                    vk::AccessFlagBits::eNone,
                    vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite);
            CinematicConstants constants;
            constants.amounts = {1.0f, std::max(settings.filmGrain, 0.0f), isSrgb(outputFormat_) ? 0.0f : 1.0f, filmFrame_};
            beginColorPass(commandBuffer, outputView, extent, vk::AttachmentLoadOp::eDontCare);
            commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *fxaaPipeline_);
            commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *cinematicPipelineLayout_, 0,
                                             *slot.aaSet[current], {});
            commandBuffer.pushConstants<CinematicConstants>(*cinematicPipelineLayout_, vk::ShaderStageFlagBits::eFragment,
                                                            0, constants);
            commandBuffer.draw(3, 1, 0, 0);
            commandBuffer.endRendering();
            historyValid_ = false;
            aaPreviousViewProjection_.reset();
            return;
        }
        barrier(commandBuffer, *history_[current].image, vk::ImageLayout::eUndefined,
                vk::ImageLayout::eColorAttachmentOptimal,
                vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eNone,
                vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite);

        // Both view-projections without the jitter: it only moves where the
        // scene was sampled, not where things are.
        const glm::mat4 viewProjection = frame.projectionUnjittered * frame.camera.view;
        CinematicConstants constants;
        const bool usable = historyValid_ && aaPreviousViewProjection_.has_value();
        if (usable)
            constants.reprojection = *aaPreviousViewProjection_ * glm::inverse(viewProjection);
        aaPreviousViewProjection_ = viewProjection;
        constants.amounts = {2.0f, usable ? 1.0f : 0.0f,
                             std::clamp(settings.taaFeedback, 0.0f, 0.97f), 0.0f};
        constants.extra = {0.0f, 0.0f, 1.0f / static_cast<float>(historyExtent_.width),
                           1.0f / static_cast<float>(historyExtent_.height)};
        cinematicPass(commandBuffer, aaPipeline_, slot.aaSet[current], history_[current],
                      vk::AttachmentLoadOp::eDontCare, constants);
        barrier(commandBuffer, *history_[current].image, vk::ImageLayout::eColorAttachmentOptimal,
                vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite,
                vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead);
        historyPrimed_[current] = true;
        historyValid_ = true;
        historyIndex_ ^= 1u;

        // 3. Sharpen and encode onto the output.
        barrier(commandBuffer, output, vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal,
                vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader,
                vk::AccessFlagBits::eNone,
                vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite);
        beginColorPass(commandBuffer, outputView, extent, vk::AttachmentLoadOp::eDontCare);
        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *presentPipeline_);
        commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *singlePipelineLayout_, 0,
                                         *presentSet_[current], {});
        commandBuffer.pushConstants<glm::vec4>(*singlePipelineLayout_, vk::ShaderStageFlagBits::eFragment, 0,
                                               glm::vec4{std::clamp(settings.aaSharpness, 0.0f, 1.0f),
                                                         std::max(settings.filmGrain, 0.0f),
                                                         isSrgb(outputFormat_) ? 0.0f : 1.0f, filmFrame_});
        commandBuffer.draw(3, 1, 0, 0);
        commandBuffer.endRendering();
    }
}
