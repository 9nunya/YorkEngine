#include "render/particle_renderer.hxx"

#include <algorithm>
#include <cstddef>
#include <cstring>

#include "util/vulkan.hxx"

namespace york::render {
    ParticleRenderer::ParticleRenderer(Device &device, const RenderPipeline &pipeline) : device_{device}, pipeline_{pipeline} {
        const vk::raii::Device &handle = device_.getDevice();
        sampler_ = handle.createSampler(vk::SamplerCreateInfo{
            .addressModeU = vk::SamplerAddressMode::eClampToEdge, .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        });
        const vk::DescriptorSetLayoutBinding binding{
            .binding = 0, .descriptorType = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eFragment,
        };
        depthLayout_ = handle.createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo{.bindingCount = 1, .pBindings = &binding});
        const vk::DescriptorPoolSize size{vk::DescriptorType::eCombinedImageSampler, kSlots};
        pool_ = handle.createDescriptorPool(vk::DescriptorPoolCreateInfo{
            .flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet, .maxSets = kSlots, .poolSizeCount = 1, .pPoolSizes = &size,
        });
        const std::array sets{vk::DescriptorSetLayout{*pipeline_.getDescriptorSetLayout()}, vk::DescriptorSetLayout{*depthLayout_}};
        constexpr vk::PushConstantRange constants{.stageFlags = vk::ShaderStageFlagBits::eFragment, .offset = 0, .size = 4 * sizeof(float)};
        layout_ = handle.createPipelineLayout(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = static_cast<uint32_t>(sets.size()), .pSetLayouts = sets.data(),
            .pushConstantRangeCount = 1, .pPushConstantRanges = &constants,
        });
        sprites_ = build(false);
        ribbons_ = build(true);
    }

    vk::raii::Pipeline ParticleRenderer::build(const bool ribbons) const {
        const std::array stages{
            vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eVertex,
                .module = pipeline_.shaderModule(ribbons ? "particle_ribbon.vert" : "particle.vert"), .pName = "main"},
            vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eFragment,
                .module = pipeline_.shaderModule(ribbons ? "particle_ribbon.frag" : "particle.frag"), .pName = "main"},
        };
        const vk::VertexInputBindingDescription binding{
            .binding = 0, .stride = static_cast<uint32_t>(ribbons ? sizeof(ParticleRibbonVertex) : sizeof(ParticleSprite)),
            .inputRate = ribbons ? vk::VertexInputRate::eVertex : vk::VertexInputRate::eInstance,
        };
        // Both are vec4s in a row.
        std::array<vk::VertexInputAttributeDescription, 5> attributes;
        for (uint32_t i = 0; i < attributes.size(); ++i)
            attributes[i] = {.location = i, .binding = 0, .format = vk::Format::eR32G32B32A32Sfloat, .offset = i * 16u};
        const vk::PipelineVertexInputStateCreateInfo input{
            .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &binding,
            .vertexAttributeDescriptionCount = ribbons ? 4u : 5u, .pVertexAttributeDescriptions = attributes.data(),
        };
        constexpr vk::PipelineInputAssemblyStateCreateInfo assembly{.topology = vk::PrimitiveTopology::eTriangleList};
        constexpr vk::PipelineViewportStateCreateInfo viewport{.viewportCount = 1, .scissorCount = 1};
        vk::PipelineRasterizationStateCreateInfo rasterization;
        rasterization.polygonMode = vk::PolygonMode::eFill;
        rasterization.cullMode = vk::CullModeFlagBits::eNone;
        rasterization.frontFace = vk::FrontFace::eCounterClockwise;
        rasterization.lineWidth = 1.0f;
        constexpr vk::PipelineMultisampleStateCreateInfo multisample{.rasterizationSamples = vk::SampleCountFlagBits::e1};
        constexpr vk::PipelineDepthStencilStateCreateInfo depth{
            .depthTestEnable = true, .depthWriteEnable = false, .depthCompareOp = vk::CompareOp::eLess,
        };
        // Premultiplied: alpha covers, what has none only adds light.
        vk::PipelineColorBlendAttachmentState blend;
        blend.blendEnable = true;
        blend.srcColorBlendFactor = vk::BlendFactor::eOne;
        blend.dstColorBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha;
        blend.colorBlendOp = vk::BlendOp::eAdd;
        blend.srcAlphaBlendFactor = vk::BlendFactor::eZero;
        blend.dstAlphaBlendFactor = vk::BlendFactor::eOne;
        blend.alphaBlendOp = vk::BlendOp::eAdd;
        blend.colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG | vk::ColorComponentFlagBits::eB |
                               vk::ColorComponentFlagBits::eA;
        const vk::PipelineColorBlendStateCreateInfo colorBlend{.attachmentCount = 1u, .pAttachments = &blend};
        constexpr std::array dynamicStates{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
        const vk::PipelineDynamicStateCreateInfo dynamic{
            .dynamicStateCount = static_cast<uint32_t>(dynamicStates.size()), .pDynamicStates = dynamicStates.data(),
        };
        constexpr vk::Format format = RenderPipeline::kSceneColorFormat;
        vk::PipelineRenderingCreateInfo rendering;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachmentFormats = &format;
        rendering.depthAttachmentFormat = pipeline_.getDepthFormat();
        vk::GraphicsPipelineCreateInfo info;
        info.pNext = &rendering;
        info.stageCount = static_cast<uint32_t>(stages.size());
        info.pStages = stages.data();
        info.pVertexInputState = &input;
        info.pInputAssemblyState = &assembly;
        info.pViewportState = &viewport;
        info.pRasterizationState = &rasterization;
        info.pMultisampleState = &multisample;
        info.pDepthStencilState = &depth;
        info.pColorBlendState = &colorBlend;
        info.pDynamicState = &dynamic;
        info.layout = *layout_;
        return device_.getDevice().createGraphicsPipeline(nullptr, info);
    }

    void ParticleRenderer::reserve(Buffer &buffer, const vk::DeviceSize bytes) const {
        if (bytes <= buffer.capacity)
            return;
        const vk::DeviceSize capacity = std::max<vk::DeviceSize>(bytes + bytes / 2, 128 * 1024);
        if (buffer.mapped)
            buffer.memory.unmapMemory();
        buffer.mapped = nullptr;
        buffer.buffer = nullptr;
        buffer.memory = nullptr;
        buffer.capacity = 0;
        auto allocation = util::vulkan::createBuffer(
            device_, capacity, vk::BufferUsageFlagBits::eVertexBuffer,
            vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
        buffer.buffer = std::move(allocation.buffer);
        buffer.memory = std::move(allocation.memory);
        buffer.mapped = buffer.memory.mapMemory(0, capacity);
        buffer.capacity = capacity;
    }

    void ParticleRenderer::record(vk::raii::CommandBuffer &commandBuffer, const uint32_t slotIndex, const RenderFrame &frame,
                                  const vk::Extent2D extent, const vk::ImageView depthView, const vk::DescriptorSet frameSet) {
        if ((frame.particles.empty() && frame.ribbons.empty()) || extent.width == 0 || extent.height == 0)
            return;
        Slot &slot = slots_[slotIndex % kSlots];
        if (!*slot.depthSet) {
            const vk::DescriptorSetLayout layout = *depthLayout_;
            slot.depthSet = std::move(device_.getDevice().allocateDescriptorSets(vk::DescriptorSetAllocateInfo{
                .descriptorPool = *pool_, .descriptorSetCount = 1, .pSetLayouts = &layout,
            }).front());
        }
        // Written every time: a view made anew may have the old one's handle.
        const vk::DescriptorImageInfo depth{*sampler_, depthView, vk::ImageLayout::eDepthStencilReadOnlyOptimal};
        device_.getDevice().updateDescriptorSets(vk::WriteDescriptorSet{
            .dstSet = *slot.depthSet, .dstBinding = 0, .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &depth,
        }, {});
        const std::array sets{frameSet, vk::DescriptorSet{*slot.depthSet}};
        commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *layout_, 0, sets, {});
        const std::array<float, 4> constants{1.0f / static_cast<float>(extent.width), 1.0f / static_cast<float>(extent.height), 0.0f, 0.0f};
        commandBuffer.pushConstants<std::array<float, 4>>(*layout_, vk::ShaderStageFlagBits::eFragment, 0, constants);
        if (!frame.ribbons.empty()) {
            reserve(slot.ribbons, frame.ribbons.size_bytes());
            std::memcpy(slot.ribbons.mapped, frame.ribbons.data(), frame.ribbons.size_bytes());
            commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *ribbons_);
            commandBuffer.bindVertexBuffers(0, *slot.ribbons.buffer, vk::DeviceSize{0});
            commandBuffer.draw(static_cast<uint32_t>(frame.ribbons.size()), 1, 0, 0);
        }
        if (!frame.particles.empty()) {
            reserve(slot.sprites, frame.particles.size_bytes());
            std::memcpy(slot.sprites.mapped, frame.particles.data(), frame.particles.size_bytes());
            commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *sprites_);
            commandBuffer.bindVertexBuffers(0, *slot.sprites.buffer, vk::DeviceSize{0});
            commandBuffer.draw(6, static_cast<uint32_t>(frame.particles.size()), 0, 0);
        }
    }
}
