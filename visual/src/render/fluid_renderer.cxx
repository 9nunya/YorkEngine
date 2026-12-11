#include "render/fluid_renderer.hxx"

#include <algorithm>
#include <cstring>
#include <limits>
#include <optional>
#include <utility>

#include "util/vulkan.hxx"

namespace york::render {
    namespace {
        constexpr vk::Format kDistanceFormat = vk::Format::eR32Sfloat;
        constexpr vk::Format kThicknessFormat = vk::Format::eR16Sfloat;
        constexpr vk::Format kFilmFormat = vk::Format::eR16G16B16A16Sfloat;
        constexpr vk::Format kDepthFormat = vk::Format::eD32Sfloat;
        constexpr vk::Format kSceneFormat = RenderPipeline::kSceneColorFormat;
        // The widest the surface filter spreads, in pixels (a drop right at
        // the lens).
        constexpr float kMaxFilterPixels = 28.0f;
        // Depth falloff of the filter, in particle radii: neighbours this far
        // apart in depth no longer blend (a sheet in front of another).
        constexpr float kFilterFalloffRadii = 2.0f;
        // Pixels round a liquid's screen rectangle its passes also cover: the
        // surface filter reaches kMaxFilterPixels across, then down.
        constexpr int kFilterMargin = 32;
        // Pixels round it copied of the scene, for what refraction bends in.
        constexpr int kRefractionMargin = 64;

        void barrier(vk::raii::CommandBuffer &commandBuffer, const vk::Image image,
                     const vk::ImageLayout oldLayout, const vk::ImageLayout newLayout,
                     const vk::PipelineStageFlags srcStage, const vk::AccessFlags srcAccess,
                     const vk::PipelineStageFlags dstStage, const vk::AccessFlags dstAccess,
                     const vk::ImageAspectFlags aspect = vk::ImageAspectFlagBits::eColor) {
            const vk::ImageMemoryBarrier imageBarrier{
                .srcAccessMask = srcAccess,
                .dstAccessMask = dstAccess,
                .oldLayout = oldLayout,
                .newLayout = newLayout,
                .srcQueueFamilyIndex = vk::QueueFamilyIgnored,
                .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
                .image = image,
                .subresourceRange = {.aspectMask = aspect, .baseMipLevel = 0, .levelCount = 1,
                                     .baseArrayLayer = 0, .layerCount = 1},
            };
            commandBuffer.pipelineBarrier(srcStage, dstStage, vk::DependencyFlags{}, nullptr, nullptr, imageBarrier);
        }

        // A fullscreen pass onto one colour target, top-left origin (vUv 0,0
        // is the first texel, as everywhere the scene image is sampled),
        // drawing only inside `area`.
        void beginFullscreen(vk::raii::CommandBuffer &commandBuffer, const vk::ImageView view,
                             const vk::Extent2D extent, const vk::AttachmentLoadOp load, const vk::Rect2D area) {
            vk::RenderingAttachmentInfo attachment;
            attachment.imageView = view;
            attachment.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
            attachment.loadOp = load;
            attachment.storeOp = vk::AttachmentStoreOp::eStore;
            attachment.clearValue = vk::ClearValue{.color = {.float32 = std::array<float, 4>{0, 0, 0, 0}}};
            vk::RenderingInfo info;
            info.renderArea = area;
            info.layerCount = 1;
            info.colorAttachmentCount = 1;
            info.pColorAttachments = &attachment;
            commandBuffer.beginRendering(info);
            commandBuffer.setViewport(0, vk::Viewport(0.0f, 0.0f, static_cast<float>(extent.width),
                                                      static_cast<float>(extent.height), 0.0f, 1.0f));
            commandBuffer.setScissor(0, area);
        }

        // The scene pass's viewport (negative height: +Y up in clip space),
        // so a splat lands on the same texel the scene's depth has there.
        void sceneViewport(vk::raii::CommandBuffer &commandBuffer, const vk::Extent2D extent, const vk::Rect2D area) {
            commandBuffer.setViewport(0, vk::Viewport(0.0f, static_cast<float>(extent.height),
                                                      static_cast<float>(extent.width),
                                                      -static_cast<float>(extent.height), 0.0f, 1.0f));
            commandBuffer.setScissor(0, area);
        }

        // Where a world box lands on screen (pixels, top-left origin), or
        // none when it is all behind the camera or off screen. A box the
        // camera is in, or that reaches behind it, is the whole screen.
        std::optional<vk::Rect2D> screenRect(const glm::vec3 low, const glm::vec3 high, const glm::mat4 &viewProjection,
                                             const vk::Extent2D extent) {
            glm::vec2 minimum{std::numeric_limits<float>::max()};
            glm::vec2 maximum{std::numeric_limits<float>::lowest()};
            int behind = 0;
            for (int corner = 0; corner < 8; ++corner) {
                const glm::vec3 point{(corner & 1) != 0 ? high.x : low.x, (corner & 2) != 0 ? high.y : low.y,
                                      (corner & 4) != 0 ? high.z : low.z};
                const glm::vec4 clip = viewProjection * glm::vec4{point, 1.0f};
                if (clip.w <= 1.0e-3f) {
                    ++behind;
                    continue;
                }
                const glm::vec2 ndc = glm::vec2{clip} / clip.w;
                const glm::vec2 pixel{(ndc.x * 0.5f + 0.5f) * static_cast<float>(extent.width),
                                      (0.5f - ndc.y * 0.5f) * static_cast<float>(extent.height)};
                minimum = glm::min(minimum, pixel);
                maximum = glm::max(maximum, pixel);
            }
            if (behind == 8)
                return std::nullopt;
            if (behind > 0)
                return vk::Rect2D{{0, 0}, extent};
            const glm::vec2 size{static_cast<float>(extent.width), static_cast<float>(extent.height)};
            minimum = glm::clamp(glm::floor(minimum), glm::vec2{0.0f}, size);
            maximum = glm::clamp(glm::ceil(maximum) + 1.0f, glm::vec2{0.0f}, size);
            if (maximum.x <= minimum.x || maximum.y <= minimum.y)
                return std::nullopt;
            return vk::Rect2D{{static_cast<int32_t>(minimum.x), static_cast<int32_t>(minimum.y)},
                              {static_cast<uint32_t>(maximum.x - minimum.x), static_cast<uint32_t>(maximum.y - minimum.y)}};
        }

        // `rect` grown by `x`, `y` pixels each side, kept on screen.
        vk::Rect2D grown(const vk::Rect2D rect, const int x, const int y, const vk::Extent2D extent) {
            const int32_t left = std::max(rect.offset.x - x, 0);
            const int32_t top = std::max(rect.offset.y - y, 0);
            const int32_t right = std::min(rect.offset.x + static_cast<int32_t>(rect.extent.width) + x,
                                           static_cast<int32_t>(extent.width));
            const int32_t bottom = std::min(rect.offset.y + static_cast<int32_t>(rect.extent.height) + y,
                                            static_cast<int32_t>(extent.height));
            return vk::Rect2D{{left, top}, {static_cast<uint32_t>(std::max(right - left, 0)),
                                            static_cast<uint32_t>(std::max(bottom - top, 0))}};
        }

        // Copies `area` of the scene into `copy` (shader-readable after).
        void copyScene(vk::raii::CommandBuffer &commandBuffer, const vk::Image sceneImage, const vk::Image copy,
                       const vk::Rect2D area) {
            constexpr auto colorOut = vk::PipelineStageFlagBits::eColorAttachmentOutput;
            constexpr auto fragment = vk::PipelineStageFlagBits::eFragmentShader;
            constexpr auto transfer = vk::PipelineStageFlagBits::eTransfer;
            barrier(commandBuffer, sceneImage, vk::ImageLayout::eColorAttachmentOptimal,
                    vk::ImageLayout::eTransferSrcOptimal, colorOut, vk::AccessFlagBits::eColorAttachmentWrite,
                    transfer, vk::AccessFlagBits::eTransferRead);
            barrier(commandBuffer, copy, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                    fragment, vk::AccessFlagBits::eShaderRead, transfer, vk::AccessFlagBits::eTransferWrite);
            const vk::ImageCopy region{
                .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .srcOffset = {area.offset.x, area.offset.y, 0},
                .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .dstOffset = {area.offset.x, area.offset.y, 0},
                .extent = {area.extent.width, area.extent.height, 1},
            };
            commandBuffer.copyImage(sceneImage, vk::ImageLayout::eTransferSrcOptimal, copy,
                                    vk::ImageLayout::eTransferDstOptimal, region);
            barrier(commandBuffer, copy, vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eShaderReadOnlyOptimal,
                    transfer, vk::AccessFlagBits::eTransferWrite, fragment, vk::AccessFlagBits::eShaderRead);
            barrier(commandBuffer, sceneImage, vk::ImageLayout::eTransferSrcOptimal,
                    vk::ImageLayout::eColorAttachmentOptimal, transfer, vk::AccessFlagBits::eTransferRead, colorOut,
                    vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite);
        }
    }

    FluidRenderer::FluidRenderer(Device &device, const RenderPipeline &pipeline)
        : device_{device}, pipeline_{pipeline} {
        const auto sampler = [&](const vk::Filter filter) {
            return device_.getDevice().createSampler(vk::SamplerCreateInfo{
                .magFilter = filter, .minFilter = filter, .mipmapMode = vk::SamplerMipmapMode::eNearest,
                .addressModeU = vk::SamplerAddressMode::eClampToEdge,
                .addressModeV = vk::SamplerAddressMode::eClampToEdge,
                .addressModeW = vk::SamplerAddressMode::eClampToEdge,
                .maxLod = 0.0f,
            });
        };
        // Distances and depths are never interpolated (an empty texel is 0,
        // blending it would pull an edge toward the camera).
        nearest_ = sampler(vk::Filter::eNearest);
        linear_ = sampler(vk::Filter::eLinear);
        createLayouts();
        createPipelines();
    }

    FluidRenderer::~FluidRenderer() = default;

    void FluidRenderer::createLayouts() {
        const vk::DescriptorSetLayoutBinding single{
            .binding = 0, .descriptorType = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eFragment,
        };
        singleLayout_ = device_.getDevice().createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo{
            .bindingCount = 1, .pBindings = &single,
        });
        std::array<vk::DescriptorSetLayoutBinding, 5> composite{};
        for (uint32_t binding = 0; binding < composite.size(); ++binding)
            composite[binding] = vk::DescriptorSetLayoutBinding{
                .binding = binding, .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment,
            };
        compositeLayout_ = device_.getDevice().createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo{
            .bindingCount = static_cast<uint32_t>(composite.size()), .pBindings = composite.data(),
        });
        std::array<vk::DescriptorSetLayoutBinding, 3> stainComposite{};
        for (uint32_t binding = 0; binding < stainComposite.size(); ++binding)
            stainComposite[binding] = vk::DescriptorSetLayoutBinding{
                .binding = binding, .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment,
            };
        stainCompositeSetLayout_ = device_.getDevice().createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo{
            .bindingCount = static_cast<uint32_t>(stainComposite.size()), .pBindings = stainComposite.data(),
        });
        // Per slot: splat, two smooth passes and the stain film (one binding
        // each), composite (five), stain composite (three).
        const vk::DescriptorPoolSize size{
            .type = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = kSlots * (4 + 5 + 3),
        };
        pool_ = device_.getDevice().createDescriptorPool(vk::DescriptorPoolCreateInfo{
            .flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
            .maxSets = kSlots * 6, .poolSizeCount = 1, .pPoolSizes = &size,
        });

        const vk::DescriptorSetLayout singleSet = *singleLayout_;
        const vk::PushConstantRange splatPush{
            .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
            .offset = 0, .size = sizeof(SplatConstants),
        };
        splatLayout_ = device_.getDevice().createPipelineLayout(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1, .pSetLayouts = &singleSet, .pushConstantRangeCount = 1, .pPushConstantRanges = &splatPush,
        });
        const vk::PushConstantRange smoothPush{
            .stageFlags = vk::ShaderStageFlagBits::eFragment, .offset = 0, .size = sizeof(SmoothConstants),
        };
        smoothLayout_ = device_.getDevice().createPipelineLayout(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1, .pSetLayouts = &singleSet, .pushConstantRangeCount = 1, .pPushConstantRanges = &smoothPush,
        });
        const vk::DescriptorSetLayout compositeSet = *compositeLayout_;
        const vk::PushConstantRange compositePush{
            .stageFlags = vk::ShaderStageFlagBits::eFragment, .offset = 0, .size = sizeof(CompositeConstants),
        };
        compositePipelineLayout_ = device_.getDevice().createPipelineLayout(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1, .pSetLayouts = &compositeSet, .pushConstantRangeCount = 1,
            .pPushConstantRanges = &compositePush,
        });
        // The stain passes read the renderer's frame set (set 0) too.
        const std::array stainSets{*pipeline_.getDescriptorSetLayout(), singleSet};
        const vk::PushConstantRange stainPush{
            .stageFlags = vk::ShaderStageFlagBits::eFragment, .offset = 0, .size = sizeof(StainConstants),
        };
        stainLayout_ = device_.getDevice().createPipelineLayout(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = static_cast<uint32_t>(stainSets.size()), .pSetLayouts = stainSets.data(),
            .pushConstantRangeCount = 1, .pPushConstantRanges = &stainPush,
        });
        const std::array stainCompositeSets{*pipeline_.getDescriptorSetLayout(), *stainCompositeSetLayout_};
        const vk::PushConstantRange stainCompositePush{
            .stageFlags = vk::ShaderStageFlagBits::eFragment, .offset = 0, .size = sizeof(StainCompositeConstants),
        };
        stainCompositeLayout_ = device_.getDevice().createPipelineLayout(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = static_cast<uint32_t>(stainCompositeSets.size()), .pSetLayouts = stainCompositeSets.data(),
            .pushConstantRangeCount = 1, .pPushConstantRanges = &stainCompositePush,
        });
    }

    vk::raii::Pipeline FluidRenderer::buildStain() const {
        const std::array stages{
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eVertex, .module = pipeline_.shaderModule("fluid_stain.vert"),
                .pName = "main",
            },
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eFragment, .module = pipeline_.shaderModule("fluid_stain.frag"),
                .pName = "main",
            },
        };
        const vk::VertexInputBindingDescription binding{
            .binding = 0, .stride = sizeof(FluidStain), .inputRate = vk::VertexInputRate::eInstance,
        };
        const std::array attributes{
            vk::VertexInputAttributeDescription{.location = 0, .binding = 0, .format = vk::Format::eR32G32B32A32Sfloat,
                                                .offset = offsetof(FluidStain, positionRadius)},
            vk::VertexInputAttributeDescription{.location = 1, .binding = 0, .format = vk::Format::eR32G32B32A32Sfloat,
                                                .offset = offsetof(FluidStain, normalThickness)},
            vk::VertexInputAttributeDescription{.location = 2, .binding = 0, .format = vk::Format::eR32G32B32A32Sfloat,
                                                .offset = offsetof(FluidStain, alongElongation)},
            vk::VertexInputAttributeDescription{.location = 3, .binding = 0, .format = vk::Format::eR32G32B32A32Sfloat,
                                                .offset = offsetof(FluidStain, params)},
        };
        const vk::PipelineVertexInputStateCreateInfo vertexInput{
            .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &binding,
            .vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size()),
            .pVertexAttributeDescriptions = attributes.data(),
        };
        constexpr vk::PipelineInputAssemblyStateCreateInfo inputAssembly{.topology = vk::PrimitiveTopology::eTriangleList};
        constexpr vk::PipelineViewportStateCreateInfo viewportState{.viewportCount = 1, .scissorCount = 1};
        vk::PipelineRasterizationStateCreateInfo rasterization;
        rasterization.polygonMode = vk::PolygonMode::eFill;
        // The vertex shader keeps only the faces turned away from the camera.
        rasterization.cullMode = vk::CullModeFlagBits::eNone;
        rasterization.frontFace = vk::FrontFace::eCounterClockwise;
        rasterization.lineWidth = 1.0f;
        constexpr vk::PipelineMultisampleStateCreateInfo multisample{.rasterizationSamples = vk::SampleCountFlagBits::e1};
        const vk::PipelineDepthStencilStateCreateInfo depthStencil{};
        // Overlapping stains are one film, as deep as the deepest of them
        // there: liquid meeting liquid levels out, so no seam shows where
        // one stain's edge lies inside another.
        const vk::PipelineColorBlendAttachmentState blend{
            .blendEnable = true,
            .srcColorBlendFactor = vk::BlendFactor::eOne, .dstColorBlendFactor = vk::BlendFactor::eOne,
            .colorBlendOp = vk::BlendOp::eMax,
            .srcAlphaBlendFactor = vk::BlendFactor::eOne, .dstAlphaBlendFactor = vk::BlendFactor::eOne,
            .alphaBlendOp = vk::BlendOp::eMax,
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
        rendering.pColorAttachmentFormats = &kFilmFormat;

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
        createInfo.layout = *stainLayout_;
        return device_.getDevice().createGraphicsPipeline(nullptr, createInfo);
    }

    vk::raii::Pipeline FluidRenderer::buildSplat(const char *fragment, const vk::Format format, const bool depthTest,
                                                 const bool additive) const {
        const std::array stages{
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eVertex, .module = pipeline_.shaderModule("fluid_splat.vert"),
                .pName = "main",
            },
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eFragment, .module = pipeline_.shaderModule(fragment),
                .pName = "main",
            },
        };
        const vk::VertexInputBindingDescription binding{
            .binding = 0, .stride = sizeof(FluidParticle), .inputRate = vk::VertexInputRate::eInstance,
        };
        const std::array attributes{
            vk::VertexInputAttributeDescription{.location = 0, .binding = 0, .format = vk::Format::eR32G32B32A32Sfloat,
                                                .offset = offsetof(FluidParticle, positionRadius)},
            vk::VertexInputAttributeDescription{.location = 1, .binding = 0, .format = vk::Format::eR32G32B32A32Sfloat,
                                                .offset = offsetof(FluidParticle, velocity)},
        };
        const vk::PipelineVertexInputStateCreateInfo vertexInput{
            .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &binding,
            .vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size()),
            .pVertexAttributeDescriptions = attributes.data(),
        };
        constexpr vk::PipelineInputAssemblyStateCreateInfo inputAssembly{.topology = vk::PrimitiveTopology::eTriangleList};
        constexpr vk::PipelineViewportStateCreateInfo viewportState{.viewportCount = 1, .scissorCount = 1};
        vk::PipelineRasterizationStateCreateInfo rasterization;
        rasterization.polygonMode = vk::PolygonMode::eFill;
        rasterization.cullMode = vk::CullModeFlagBits::eNone;
        rasterization.frontFace = vk::FrontFace::eCounterClockwise;
        rasterization.lineWidth = 1.0f;
        constexpr vk::PipelineMultisampleStateCreateInfo multisample{.rasterizationSamples = vk::SampleCountFlagBits::e1};
        const vk::PipelineDepthStencilStateCreateInfo depthStencil{
            .depthTestEnable = depthTest, .depthWriteEnable = depthTest, .depthCompareOp = vk::CompareOp::eLess,
        };
        const vk::PipelineColorBlendAttachmentState blend{
            .blendEnable = additive,
            .srcColorBlendFactor = vk::BlendFactor::eOne, .dstColorBlendFactor = vk::BlendFactor::eOne,
            .colorBlendOp = vk::BlendOp::eAdd,
            .srcAlphaBlendFactor = vk::BlendFactor::eOne, .dstAlphaBlendFactor = vk::BlendFactor::eOne,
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
        rendering.depthAttachmentFormat = depthTest ? kDepthFormat : vk::Format::eUndefined;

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
        createInfo.layout = *splatLayout_;
        return device_.getDevice().createGraphicsPipeline(nullptr, createInfo);
    }

    vk::raii::Pipeline FluidRenderer::buildFullscreen(const char *fragment, const vk::Format format,
                                                      const vk::raii::PipelineLayout &layout) const {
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
            .blendEnable = false,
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

    void FluidRenderer::createPipelines() {
        depthPipeline_ = buildSplat("fluid_depth.frag", kDistanceFormat, true, false);
        thicknessPipeline_ = buildSplat("fluid_thickness.frag", kThicknessFormat, false, true);
        smoothPipeline_ = buildFullscreen("fluid_smooth.frag", kDistanceFormat, smoothLayout_);
        compositePipeline_ = buildFullscreen("fluid_composite.frag", kSceneFormat, compositePipelineLayout_);
        stainPipeline_ = buildStain();
        stainCompositePipeline_ = buildFullscreen("fluid_stain_composite.frag", kSceneFormat, stainCompositeLayout_);
    }

    FluidRenderer::Image FluidRenderer::createImage(const vk::Extent2D extent, const vk::Format format,
                                                    const vk::ImageUsageFlags usage,
                                                    const vk::ImageAspectFlags aspect) const {
        Image result;
        result.image = device_.getDevice().createImage(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D, .format = format, .extent = {extent.width, extent.height, 1},
            .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal, .usage = usage, .sharingMode = vk::SharingMode::eExclusive,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        const vk::MemoryRequirements requirements = result.image.getMemoryRequirements();
        result.memory = device_.getDevice().allocateMemory(vk::MemoryAllocateInfo{
            .allocationSize = requirements.size,
            .memoryTypeIndex = util::vulkan::findMemoryType(device_, requirements.memoryTypeBits,
                                                            vk::MemoryPropertyFlagBits::eDeviceLocal),
        });
        result.image.bindMemory(*result.memory, 0);
        result.view = device_.getDevice().createImageView(vk::ImageViewCreateInfo{
            .image = *result.image, .viewType = vk::ImageViewType::e2D, .format = format,
            .subresourceRange = {.aspectMask = aspect, .baseMipLevel = 0, .levelCount = 1,
                                 .baseArrayLayer = 0, .layerCount = 1},
        });
        return result;
    }

    void FluidRenderer::rebuild(Slot &slot, const vk::Extent2D extent) {
        const auto colorTarget = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled;
        slot.distance = createImage(extent, kDistanceFormat, colorTarget, vk::ImageAspectFlagBits::eColor);
        slot.depth = createImage(extent, kDepthFormat, vk::ImageUsageFlagBits::eDepthStencilAttachment,
                                 vk::ImageAspectFlagBits::eDepth);
        slot.thickness = createImage(extent, kThicknessFormat, colorTarget, vk::ImageAspectFlagBits::eColor);
        slot.smoothA = createImage(extent, kDistanceFormat, colorTarget, vk::ImageAspectFlagBits::eColor);
        slot.smoothB = createImage(extent, kDistanceFormat, colorTarget, vk::ImageAspectFlagBits::eColor);
        slot.copy = createImage(extent, kSceneFormat,
                                vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
                                vk::ImageAspectFlagBits::eColor);
        slot.film = createImage(extent, kFilmFormat, colorTarget, vk::ImageAspectFlagBits::eColor);
        slot.extent = extent;
        const auto allocate = [&](const vk::raii::DescriptorSetLayout &layout) {
            const vk::DescriptorSetLayout handle = *layout;
            auto sets = device_.getDevice().allocateDescriptorSets(vk::DescriptorSetAllocateInfo{
                .descriptorPool = *pool_, .descriptorSetCount = 1, .pSetLayouts = &handle,
            });
            return std::move(sets.front());
        };
        if (!*slot.splatSet) {
            slot.splatSet = allocate(singleLayout_);
            slot.smoothASet = allocate(singleLayout_);
            slot.smoothBSet = allocate(singleLayout_);
            slot.compositeSet = allocate(compositeLayout_);
            slot.stainSet = allocate(singleLayout_);
            slot.stainCompositeSet = allocate(stainCompositeSetLayout_);
        }
    }

    void FluidRenderer::reserve(Buffer &buffer, const vk::DeviceSize bytes) const {
        if (bytes <= buffer.capacity)
            return;
        // Grow by half again so a pouring liquid does not remake it every frame.
        const vk::DeviceSize capacity = std::max<vk::DeviceSize>(bytes + bytes / 2, 64 * 1024);
        if (buffer.mapped)
            buffer.memory.unmapMemory();
        buffer.mapped = nullptr;
        buffer.buffer = nullptr;
        buffer.memory = nullptr;
        auto allocation = util::vulkan::createBuffer(
            device_, capacity, vk::BufferUsageFlagBits::eVertexBuffer,
            vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
        buffer.buffer = std::move(allocation.buffer);
        buffer.memory = std::move(allocation.memory);
        buffer.mapped = buffer.memory.mapMemory(0, capacity);
        buffer.capacity = capacity;
    }

    void FluidRenderer::writeSets(Slot &slot, const vk::ImageView depthView, const vk::ImageView skyMap,
                                  const vk::Sampler skySampler) {
        const vk::DescriptorImageInfo sceneDepth{*nearest_, depthView, vk::ImageLayout::eDepthStencilReadOnlyOptimal};
        const vk::DescriptorImageInfo distance{*nearest_, *slot.distance.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo smoothA{*nearest_, *slot.smoothA.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const std::array composite{
            vk::DescriptorImageInfo{*nearest_, *slot.smoothB.view, vk::ImageLayout::eShaderReadOnlyOptimal},
            vk::DescriptorImageInfo{*linear_, *slot.thickness.view, vk::ImageLayout::eShaderReadOnlyOptimal},
            vk::DescriptorImageInfo{*linear_, *slot.copy.view, vk::ImageLayout::eShaderReadOnlyOptimal},
            sceneDepth,
            vk::DescriptorImageInfo{skySampler, skyMap, vk::ImageLayout::eShaderReadOnlyOptimal},
        };
        const auto write = [](const vk::raii::DescriptorSet &set, const uint32_t binding,
                              const vk::DescriptorImageInfo &info) {
            return vk::WriteDescriptorSet{.dstSet = *set, .dstBinding = binding, .descriptorCount = 1,
                                          .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                                          .pImageInfo = &info};
        };
        const std::array stainComposite{
            vk::DescriptorImageInfo{*nearest_, *slot.film.view, vk::ImageLayout::eShaderReadOnlyOptimal},
            vk::DescriptorImageInfo{*nearest_, *slot.copy.view, vk::ImageLayout::eShaderReadOnlyOptimal},
            sceneDepth,
        };
        std::array<vk::WriteDescriptorSet, 4 + composite.size() + stainComposite.size()> writes{};
        writes[0] = write(slot.splatSet, 0, sceneDepth);
        writes[1] = write(slot.smoothASet, 0, distance);
        writes[2] = write(slot.smoothBSet, 0, smoothA);
        writes[3] = write(slot.stainSet, 0, sceneDepth);
        for (uint32_t binding = 0; binding < composite.size(); ++binding)
            writes[4 + binding] = write(slot.compositeSet, binding, composite[binding]);
        for (uint32_t binding = 0; binding < stainComposite.size(); ++binding)
            writes[4 + composite.size() + binding] = write(slot.stainCompositeSet, binding, stainComposite[binding]);
        device_.getDevice().updateDescriptorSets(writes, {});
    }

    FluidRenderer::Slot &FluidRenderer::prepare(const uint32_t slotIndex, const vk::Extent2D extent,
                                                const vk::ImageView depthView, const vk::ImageView skyMap,
                                                const vk::Sampler skySampler) {
        Slot &slot = slots_[slotIndex % kSlots];
        if (slot.prepared)
            return slot;
        if (slot.extent != extent || !*slot.distance.image)
            rebuild(slot, extent);
        // This slot's fence has signalled: its sets and buffers are free.
        writeSets(slot, depthView, skyMap, skySampler);
        slot.prepared = true;
        return slot;
    }

    void FluidRenderer::sunlight(const RenderFrame &frame, glm::vec4 &sun, glm::vec4 &sunColor, glm::vec4 &ambient) {
        if (frame.sky.enabled) {
            sun = glm::vec4{glm::normalize(frame.sky.sunDirection), std::max(frame.sky.sunIlluminance, 0.0f)};
            sunColor = glm::vec4{frame.sky.sunTint, std::max(frame.sky.ambientIntensity, 0.0f)};
            ambient = glm::vec4{0.0f};
            return;
        }
        sun = glm::vec4{0.0f, 1.0f, 0.0f, 0.0f};
        sunColor = glm::vec4{1.0f, 1.0f, 1.0f, 0.0f};
        for (const types::Light &light : frame.lights)
            if (light.type == types::LightType::Directional) {
                sun = glm::vec4{glm::normalize(light.directionToLight), light.intensity};
                sunColor = glm::vec4{light.color, 0.0f};
                break;
            }
        ambient = glm::vec4{frame.ambientColor, 0.0f};
    }

    void FluidRenderer::recordStains(vk::raii::CommandBuffer &commandBuffer, const uint32_t slotIndex,
                                     const RenderFrame &frame, const vk::Image sceneImage, const vk::Extent2D extent,
                                     const vk::ImageView sceneView, const vk::ImageView depthView,
                                     const vk::DescriptorSet frameSet, const vk::ImageView skyMap,
                                     const vk::Sampler skySampler) {
        // A new frame for this slot: its sets are written afresh once.
        slots_[slotIndex % kSlots].prepared = false;
        std::size_t total = 0;
        for (const FluidDraw &fluid : frame.fluids)
            total += fluid.stains.size();
        if (total == 0 || extent.width == 0 || extent.height == 0)
            return;
        Slot &slot = prepare(slotIndex, extent, depthView, skyMap, skySampler);
        reserve(slot.stains, total * sizeof(FluidStain));
        {
            auto *bytes = static_cast<std::byte *>(slot.stains.mapped);
            std::size_t offset = 0;
            for (const FluidDraw &fluid : frame.fluids) {
                std::memcpy(bytes + offset, fluid.stains.data(), fluid.stains.size_bytes());
                offset += fluid.stains.size_bytes();
            }
        }

        const glm::mat4 viewProjection = frame.camera.projection * frame.camera.view;
        StainCompositeConstants shared;
        sunlight(frame, shared.sun, shared.sunColor, shared.ambient);
        const StainConstants stainConstants{
            .params = {1.0f / static_cast<float>(extent.width), 1.0f / static_cast<float>(extent.height), 0.0f, 0.0f},
        };
        constexpr auto colorOut = vk::PipelineStageFlagBits::eColorAttachmentOutput;
        constexpr auto fragment = vk::PipelineStageFlagBits::eFragmentShader;
        vk::DeviceSize stainOffset = 0;
        for (const FluidDraw &fluid : frame.fluids) {
            const auto count = static_cast<uint32_t>(fluid.stains.size());
            if (count == 0)
                continue;
            const vk::DeviceSize thisOffset = stainOffset;
            stainOffset += fluid.stains.size_bytes();
            // The screen the stains can reach: their boxes, sized as the
            // vertex shader sizes them (fluid_stain.vert).
            glm::vec3 low{std::numeric_limits<float>::max()};
            glm::vec3 high{std::numeric_limits<float>::lowest()};
            for (const FluidStain &stain : fluid.stains) {
                const float radius = stain.positionRadius.w;
                const float splash = stain.params.w;
                const float ahead = radius * std::max(stain.alongElongation.w, 1.0f) * (2.4f + 4.6f * splash);
                const float side = radius * (2.4f + 1.2f * splash);
                const float reach = std::max(ahead, side) + stain.params.z + 0.03f + radius * 0.15f;
                low = glm::min(low, glm::vec3{stain.positionRadius} - reach);
                high = glm::max(high, glm::vec3{stain.positionRadius} + reach);
            }
            const std::optional<vk::Rect2D> onScreen = screenRect(low, high, viewProjection, extent);
            if (!onScreen)
                continue;
            // A pixel's neighbours are read for the film's slope.
            const vk::Rect2D area = grown(*onScreen, 2, 2, extent);

            // 1. The film.
            barrier(commandBuffer, *slot.film.image, vk::ImageLayout::eUndefined,
                    vk::ImageLayout::eColorAttachmentOptimal, fragment, vk::AccessFlagBits::eShaderRead, colorOut,
                    vk::AccessFlagBits::eColorAttachmentWrite);
            {
                vk::RenderingAttachmentInfo color;
                color.imageView = *slot.film.view;
                color.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
                color.loadOp = vk::AttachmentLoadOp::eClear;
                color.storeOp = vk::AttachmentStoreOp::eStore;
                color.clearValue = vk::ClearValue{.color = {.float32 = std::array<float, 4>{0, 0, 0, 0}}};
                vk::RenderingInfo info;
                info.renderArea = area;
                info.layerCount = 1;
                info.colorAttachmentCount = 1;
                info.pColorAttachments = &color;
                commandBuffer.beginRendering(info);
                sceneViewport(commandBuffer, extent, area);
                commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *stainPipeline_);
                const std::array sets{frameSet, *slot.stainSet};
                commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *stainLayout_, 0, sets, {});
                commandBuffer.pushConstants<StainConstants>(*stainLayout_, vk::ShaderStageFlagBits::eFragment, 0,
                                                            stainConstants);
                const vk::DeviceSize offsets[]{thisOffset};
                commandBuffer.bindVertexBuffers(0, *slot.stains.buffer, offsets);
                commandBuffer.draw(36, count, 0, 0);
                commandBuffer.endRendering();
            }
            barrier(commandBuffer, *slot.film.image, vk::ImageLayout::eColorAttachmentOptimal,
                    vk::ImageLayout::eShaderReadOnlyOptimal, colorOut, vk::AccessFlagBits::eColorAttachmentWrite,
                    fragment, vk::AccessFlagBits::eShaderRead);

            // 2. The surface under it as it is, then the film shaded over it.
            copyScene(commandBuffer, sceneImage, *slot.copy.image, area);
            StainCompositeConstants composite = shared;
            composite.absorption = glm::vec4{glm::max(fluid.absorption, glm::vec3{0.0f}),
                                             std::clamp(fluid.opacity, 0.0f, 1.0f)};
            composite.albedo = glm::vec4{fluid.albedo, std::clamp(fluid.roughness, 0.0f, 1.0f)};
            composite.dried = glm::vec4{fluid.driedColor, std::clamp(fluid.wetting, 0.0f, 1.0f)};
            composite.params = {1.0f / static_cast<float>(extent.width), 1.0f / static_cast<float>(extent.height),
                                std::clamp(fluid.reflectance, 0.0f, 1.0f), std::clamp(fluid.iridescence, 0.0f, 1.0f)};
            composite.ambient.w = std::max(fluid.scattering, 0.0f);
            beginFullscreen(commandBuffer, sceneView, extent, vk::AttachmentLoadOp::eLoad, *onScreen);
            commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *stainCompositePipeline_);
            const std::array sets{frameSet, *slot.stainCompositeSet};
            commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *stainCompositeLayout_, 0, sets, {});
            commandBuffer.pushConstants<StainCompositeConstants>(*stainCompositeLayout_,
                                                                 vk::ShaderStageFlagBits::eFragment, 0, composite);
            commandBuffer.draw(3, 1, 0, 0);
            commandBuffer.endRendering();
        }
    }

    void FluidRenderer::record(vk::raii::CommandBuffer &commandBuffer, const uint32_t slotIndex,
                               const RenderFrame &frame, const vk::Image sceneImage, const vk::Extent2D extent,
                               const vk::ImageView sceneView, const vk::ImageView depthView,
                               const vk::ImageView skyMap, const vk::Sampler skySampler) {
        // The last of the frame's passes: the slot's sets are written afresh
        // next frame, whatever was drawn before (or not) this one.
        struct Done {
            Slot &slot;
            ~Done() { slot.prepared = false; }
        } done{slots_[slotIndex % kSlots]};
        std::size_t total = 0;
        for (const FluidDraw &fluid : frame.fluids)
            total += fluid.particles.size();
        if (total == 0 || extent.width == 0 || extent.height == 0)
            return;
        Slot &slot = prepare(slotIndex, extent, depthView, skyMap, skySampler);
        reserve(slot.particles, total * sizeof(FluidParticle));
        {
            auto *bytes = static_cast<std::byte *>(slot.particles.mapped);
            std::size_t offset = 0;
            for (const FluidDraw &fluid : frame.fluids) {
                std::memcpy(bytes + offset, fluid.particles.data(), fluid.particles.size_bytes());
                offset += fluid.particles.size_bytes();
            }
        }

        const glm::mat4 &view = frame.camera.view;
        const glm::mat4 &projection = frame.camera.projection;
        const glm::mat3 viewToWorld = glm::transpose(glm::mat3{view});
        // Pixels per metre at one metre away (screen height / 2 * P11).
        const float pixelsPerMetre = projection[1][1] * static_cast<float>(extent.height) * 0.5f;

        CompositeConstants shared;
        shared.projection = {projection[0][0], projection[1][1], projection[2][2], projection[3][2]};
        shared.viewToWorld0 = glm::vec4{viewToWorld[0], 0.0f};
        shared.viewToWorld1 = glm::vec4{viewToWorld[1], 0.0f};
        shared.viewToWorld2 = glm::vec4{viewToWorld[2], 0.0f};
        sunlight(frame, shared.sun, shared.sunColor, shared.ambient);
        const glm::mat4 viewProjection = projection * view;

        constexpr auto colorOut = vk::PipelineStageFlagBits::eColorAttachmentOutput;
        constexpr auto fragment = vk::PipelineStageFlagBits::eFragmentShader;
        vk::DeviceSize particleOffset = 0;
        for (const FluidDraw &fluid : frame.fluids) {
            const auto count = static_cast<uint32_t>(fluid.particles.size());
            if (count == 0)
                continue;
            const vk::DeviceSize thisOffset = particleOffset;
            particleOffset += fluid.particles.size_bytes();
            float radius = 0.0f;
            float largest = 0.0f;
            glm::vec3 low{std::numeric_limits<float>::max()};
            glm::vec3 high{std::numeric_limits<float>::lowest()};
            for (const FluidParticle &particle : fluid.particles) {
                radius += particle.positionRadius.w;
                largest = std::max(largest, particle.positionRadius.w);
                low = glm::min(low, glm::vec3{particle.positionRadius});
                high = glm::max(high, glm::vec3{particle.positionRadius});
            }
            radius /= static_cast<float>(count);
            // Only the part of the screen the liquid is on is worked on: its
            // drops (streaks at their longest), the filter's reach round them
            // for the surface, what refraction can bend in for the copy.
            const float reach = largest * std::max(fluid.maxStretch, 1.0f);
            const std::optional<vk::Rect2D> onScreen = screenRect(low - reach, high + reach, viewProjection, extent);
            if (!onScreen)
                continue;
            const vk::Rect2D surfaceArea = grown(*onScreen, 1, 1, extent);
            const vk::Rect2D splatArea = grown(*onScreen, kFilterMargin, kFilterMargin, extent);
            const vk::Rect2D acrossArea = grown(*onScreen, 2, kFilterMargin - 1, extent);
            const vk::Rect2D downArea = grown(*onScreen, 2, 2, extent);
            const vk::Rect2D copyArea = grown(*onScreen, kRefractionMargin, kRefractionMargin, extent);

            // 1 + 2. Depth (nearest front) and thickness of every drop.
            barrier(commandBuffer, *slot.distance.image, vk::ImageLayout::eUndefined,
                    vk::ImageLayout::eColorAttachmentOptimal, fragment, vk::AccessFlagBits::eShaderRead, colorOut,
                    vk::AccessFlagBits::eColorAttachmentWrite);
            barrier(commandBuffer, *slot.thickness.image, vk::ImageLayout::eUndefined,
                    vk::ImageLayout::eColorAttachmentOptimal, fragment, vk::AccessFlagBits::eShaderRead, colorOut,
                    vk::AccessFlagBits::eColorAttachmentWrite);
            barrier(commandBuffer, *slot.depth.image, vk::ImageLayout::eUndefined,
                    vk::ImageLayout::eDepthStencilAttachmentOptimal, vk::PipelineStageFlagBits::eLateFragmentTests,
                    vk::AccessFlagBits::eDepthStencilAttachmentWrite, vk::PipelineStageFlagBits::eEarlyFragmentTests,
                    vk::AccessFlagBits::eDepthStencilAttachmentRead | vk::AccessFlagBits::eDepthStencilAttachmentWrite,
                    vk::ImageAspectFlagBits::eDepth);

            SplatConstants splat;
            splat.view = view;
            splat.projection = projection;
            splat.params = {std::max(fluid.stretch, 0.0f), 1.0f, std::max(fluid.maxStretch, 1.0f), 0.0f};
            const vk::DeviceSize offsets[]{thisOffset};
            {
                vk::RenderingAttachmentInfo color;
                color.imageView = *slot.distance.view;
                color.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
                color.loadOp = vk::AttachmentLoadOp::eClear;
                color.storeOp = vk::AttachmentStoreOp::eStore;
                color.clearValue = vk::ClearValue{.color = {.float32 = std::array<float, 4>{0, 0, 0, 0}}};
                vk::RenderingAttachmentInfo depth;
                depth.imageView = *slot.depth.view;
                depth.imageLayout = vk::ImageLayout::eDepthStencilAttachmentOptimal;
                depth.loadOp = vk::AttachmentLoadOp::eClear;
                depth.storeOp = vk::AttachmentStoreOp::eDontCare;
                depth.clearValue = vk::ClearValue{.depthStencil = {.depth = 1.0f, .stencil = 0}};
                vk::RenderingInfo info;
                info.renderArea = splatArea;
                info.layerCount = 1;
                info.colorAttachmentCount = 1;
                info.pColorAttachments = &color;
                info.pDepthAttachment = &depth;
                commandBuffer.beginRendering(info);
                sceneViewport(commandBuffer, extent, splatArea);
                commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *depthPipeline_);
                commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *splatLayout_, 0, *slot.splatSet, {});
                commandBuffer.pushConstants<SplatConstants>(
                    *splatLayout_, vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment, 0, splat);
                commandBuffer.bindVertexBuffers(0, *slot.particles.buffer, offsets);
                commandBuffer.draw(6, count, 0, 0);
                commandBuffer.endRendering();
            }
            {
                vk::RenderingAttachmentInfo color;
                color.imageView = *slot.thickness.view;
                color.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
                color.loadOp = vk::AttachmentLoadOp::eClear;
                color.storeOp = vk::AttachmentStoreOp::eStore;
                color.clearValue = vk::ClearValue{.color = {.float32 = std::array<float, 4>{0, 0, 0, 0}}};
                vk::RenderingInfo info;
                info.renderArea = splatArea;
                info.layerCount = 1;
                info.colorAttachmentCount = 1;
                info.pColorAttachments = &color;
                commandBuffer.beginRendering(info);
                sceneViewport(commandBuffer, extent, splatArea);
                commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *thicknessPipeline_);
                commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *splatLayout_, 0, *slot.splatSet, {});
                commandBuffer.pushConstants<SplatConstants>(
                    *splatLayout_, vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment, 0, splat);
                commandBuffer.bindVertexBuffers(0, *slot.particles.buffer, offsets);
                commandBuffer.draw(6, count, 0, 0);
                commandBuffer.endRendering();
            }
            barrier(commandBuffer, *slot.distance.image, vk::ImageLayout::eColorAttachmentOptimal,
                    vk::ImageLayout::eShaderReadOnlyOptimal, colorOut, vk::AccessFlagBits::eColorAttachmentWrite,
                    fragment, vk::AccessFlagBits::eShaderRead);
            barrier(commandBuffer, *slot.thickness.image, vk::ImageLayout::eColorAttachmentOptimal,
                    vk::ImageLayout::eShaderReadOnlyOptimal, colorOut, vk::AccessFlagBits::eColorAttachmentWrite,
                    fragment, vk::AccessFlagBits::eShaderRead);

            // 3. The surface: filtered across, then down.
            SmoothConstants smooth;
            smooth.params = {radius * std::max(fluid.smoothing, 0.5f), pixelsPerMetre,
                             radius * kFilterFalloffRadii, kMaxFilterPixels};
            const std::array<std::pair<const Image *, const Image *>, 2> passes{
                std::pair{&slot.distance, &slot.smoothA}, std::pair{&slot.smoothA, &slot.smoothB}};
            for (std::size_t pass = 0; pass < passes.size(); ++pass) {
                const Image &target = *passes[pass].second;
                barrier(commandBuffer, *target.image, vk::ImageLayout::eUndefined,
                        vk::ImageLayout::eColorAttachmentOptimal, fragment, vk::AccessFlagBits::eShaderRead, colorOut,
                        vk::AccessFlagBits::eColorAttachmentWrite);
                smooth.step = pass == 0 ? glm::vec4{1.0f / static_cast<float>(extent.width), 0.0f, 0.0f, 0.0f}
                                        : glm::vec4{0.0f, 1.0f / static_cast<float>(extent.height), 0.0f, 0.0f};
                beginFullscreen(commandBuffer, *target.view, extent, vk::AttachmentLoadOp::eDontCare,
                                pass == 0 ? acrossArea : downArea);
                commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *smoothPipeline_);
                commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *smoothLayout_, 0,
                                                 pass == 0 ? *slot.smoothASet : *slot.smoothBSet, {});
                commandBuffer.pushConstants<SmoothConstants>(*smoothLayout_, vk::ShaderStageFlagBits::eFragment, 0,
                                                             smooth);
                commandBuffer.draw(3, 1, 0, 0);
                commandBuffer.endRendering();
                barrier(commandBuffer, *target.image, vk::ImageLayout::eColorAttachmentOptimal,
                        vk::ImageLayout::eShaderReadOnlyOptimal, colorOut, vk::AccessFlagBits::eColorAttachmentWrite,
                        fragment, vk::AccessFlagBits::eShaderRead);
            }

            // 4. The scene as it is (this liquid refracts what is behind,
            // earlier liquids included), then the surface over it.
            copyScene(commandBuffer, sceneImage, *slot.copy.image, copyArea);

            CompositeConstants composite = shared;
            composite.absorption = glm::vec4{glm::max(fluid.absorption, glm::vec3{0.0f}),
                                             std::clamp(fluid.opacity, 0.0f, 1.0f)};
            composite.albedo = glm::vec4{fluid.albedo, std::clamp(fluid.roughness, 0.0f, 1.0f)};
            composite.ambient.w = std::max(fluid.scattering, 0.0f);
            composite.params = {1.0f / static_cast<float>(extent.width), 1.0f / static_cast<float>(extent.height),
                                fluid.refraction, std::clamp(fluid.reflectance, 0.0f, 1.0f)};
            const glm::vec2 texel{1.0f / static_cast<float>(extent.width), 1.0f / static_cast<float>(extent.height)};
            composite.copied = glm::vec4{
                (static_cast<float>(copyArea.offset.x) + 0.5f) * texel.x,
                (static_cast<float>(copyArea.offset.y) + 0.5f) * texel.y,
                (static_cast<float>(copyArea.offset.x + static_cast<int32_t>(copyArea.extent.width)) - 0.5f) * texel.x,
                (static_cast<float>(copyArea.offset.y + static_cast<int32_t>(copyArea.extent.height)) - 0.5f) * texel.y};
            beginFullscreen(commandBuffer, sceneView, extent, vk::AttachmentLoadOp::eLoad, surfaceArea);
            commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *compositePipeline_);
            commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *compositePipelineLayout_, 0,
                                             *slot.compositeSet, {});
            commandBuffer.pushConstants<CompositeConstants>(*compositePipelineLayout_,
                                                            vk::ShaderStageFlagBits::eFragment, 0, composite);
            commandBuffer.draw(3, 1, 0, 0);
            commandBuffer.endRendering();
        }
    }
}
