#include "render/ui_overlay.hxx"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <stdexcept>

#include <glm/glm.hpp>

#include "util/logger.hxx"

namespace york::render {
    namespace {
        // std430 push block shared by ui.vert and ui.frag.
        struct UiConstants {
            glm::vec4 transform;
        };
        static_assert(sizeof(UiConstants) == 16);

        constexpr uint32_t kSetsPerPool = 64;

        void imageBarrier(vk::raii::CommandBuffer &commandBuffer, const vk::Image image,
                          const vk::ImageLayout oldLayout, const vk::ImageLayout newLayout,
                          const vk::PipelineStageFlags srcStage, const vk::AccessFlags srcAccess,
                          const vk::PipelineStageFlags dstStage, const vk::AccessFlags dstAccess) {
            const vk::ImageMemoryBarrier barrier{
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
            commandBuffer.pipelineBarrier(srcStage, dstStage, vk::DependencyFlags{}, nullptr, nullptr, barrier);
        }
    }

    UiOverlay::UiOverlay(Device &device, const RenderPipeline &pipeline)
        : device_{device}, pipeline_{pipeline}, format_{pipeline.getColorFormat()} {
        // A game packed before the UI existed has no UI shaders; it simply
        // draws no UI instead of failing to start.
        if (!pipeline_.hasShader("ui.vert") || !pipeline_.hasShader("ui.frag")) {
            LOG_INFO("ui overlay: shaders unavailable, the in-game UI will not be drawn");
            return;
        }

        const vk::DescriptorSetLayoutBinding binding{
            .binding = 0,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eFragment,
        };
        setLayout_ = device_.getDevice().createDescriptorSetLayout(
            vk::DescriptorSetLayoutCreateInfo{.bindingCount = 1, .pBindings = &binding});

        sampler_ = device_.getDevice().createSampler(vk::SamplerCreateInfo{
            .magFilter = vk::Filter::eLinear,
            .minFilter = vk::Filter::eLinear,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
            .maxAnisotropy = 1.0f,
            .compareOp = vk::CompareOp::eNever,
            .borderColor = vk::BorderColor::eFloatTransparentBlack,
        });

        createPipeline();
        available_ = true;

        // Texture 0: one white texel, so untextured quads sample 1.
        auto white = createTexture(1, 1, false);
        textures_[0] = white;
        pending_.push_back({white, 1, 1, {255, 255, 255, 255}});
    }

    UiOverlay::~UiOverlay() = default;

    void UiOverlay::createPipeline() {
        const vk::PushConstantRange push{
            .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
            .offset = 0,
            .size = sizeof(UiConstants),
        };
        const vk::DescriptorSetLayout setLayout = *setLayout_;
        layout_ = device_.getDevice().createPipelineLayout(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1, .pSetLayouts = &setLayout, .pushConstantRangeCount = 1, .pPushConstantRanges = &push,
        });

        const std::array stages{
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eVertex, .module = pipeline_.shaderModule("ui.vert"), .pName = "main",
            },
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eFragment, .module = pipeline_.shaderModule("ui.frag"), .pName = "main",
            },
        };
        const vk::VertexInputBindingDescription vertexBinding{
            .binding = 0, .stride = sizeof(types::UiVertex), .inputRate = vk::VertexInputRate::eVertex,
        };
        const std::array attributes{
            vk::VertexInputAttributeDescription{.location = 0, .binding = 0, .format = vk::Format::eR32G32Sfloat,
                                                .offset = offsetof(types::UiVertex, position)},
            vk::VertexInputAttributeDescription{.location = 1, .binding = 0, .format = vk::Format::eR32G32Sfloat,
                                                .offset = offsetof(types::UiVertex, uv)},
            vk::VertexInputAttributeDescription{.location = 2, .binding = 0, .format = vk::Format::eR32G32B32A32Sfloat,
                                                .offset = offsetof(types::UiVertex, color)},
            vk::VertexInputAttributeDescription{.location = 3, .binding = 0, .format = vk::Format::eR32G32B32A32Sfloat,
                                                .offset = offsetof(types::UiVertex, shape)},
            vk::VertexInputAttributeDescription{.location = 4, .binding = 0, .format = vk::Format::eR32G32B32A32Sfloat,
                                                .offset = offsetof(types::UiVertex, params)},
        };
        const vk::PipelineVertexInputStateCreateInfo vertexInput{
            .vertexBindingDescriptionCount = 1,
            .pVertexBindingDescriptions = &vertexBinding,
            .vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size()),
            .pVertexAttributeDescriptions = attributes.data(),
        };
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
        // Straight alpha (ui_draw.hxx): colour over what is there; the
        // target's alpha is left alone.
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
        pipelineHandle_ = device_.getDevice().createGraphicsPipeline(nullptr, createInfo);
        LOG_INFO("created ui overlay pipeline");
    }

    std::shared_ptr<UiOverlay::Texture> UiOverlay::createTexture(const uint32_t width, const uint32_t height,
                                                                 const bool srgb) {
        const vk::Format format = srgb ? vk::Format::eR8G8B8A8Srgb : vk::Format::eR8G8B8A8Unorm;
        auto texture = std::make_shared<Texture>();
        texture->image = device_.getDevice().createImage(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
            .sharingMode = vk::SharingMode::eExclusive,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        const vk::MemoryRequirements requirements = texture->image.getMemoryRequirements();
        texture->memory = device_.getDevice().allocateMemory(vk::MemoryAllocateInfo{
            .allocationSize = requirements.size,
            .memoryTypeIndex = util::vulkan::findMemoryType(
                device_, requirements.memoryTypeBits, vk::MemoryPropertyFlagBits::eDeviceLocal),
        });
        texture->image.bindMemory(*texture->memory, 0);
        texture->view = device_.getDevice().createImageView(vk::ImageViewCreateInfo{
            .image = *texture->image,
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = {
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1,
            },
        });

        const vk::DescriptorSetLayout setLayout = *setLayout_;
        const auto allocate = [&]() -> bool {
            if (pools_.empty())
                return false;
            try {
                auto sets = device_.getDevice().allocateDescriptorSets(vk::DescriptorSetAllocateInfo{
                    .descriptorPool = *pools_.back(), .descriptorSetCount = 1, .pSetLayouts = &setLayout,
                });
                texture->descriptorSet = std::move(sets.front());
                return true;
            } catch (const vk::OutOfPoolMemoryError &) {
                return false;
            } catch (const vk::FragmentedPoolError &) {
                return false;
            }
        };
        if (!allocate()) {
            const vk::DescriptorPoolSize poolSize{
                .type = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = kSetsPerPool,
            };
            pools_.push_back(device_.getDevice().createDescriptorPool(vk::DescriptorPoolCreateInfo{
                .flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
                .maxSets = kSetsPerPool, .poolSizeCount = 1, .pPoolSizes = &poolSize,
            }));
            if (!allocate())
                throw std::runtime_error("ui overlay: could not allocate a texture descriptor set");
        }
        const vk::DescriptorImageInfo imageInfo{
            .sampler = *sampler_,
            .imageView = *texture->view,
            .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        };
        device_.getDevice().updateDescriptorSets(vk::WriteDescriptorSet{
            .dstSet = *texture->descriptorSet,
            .dstBinding = 0,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            .pImageInfo = &imageInfo,
        }, {});
        return texture;
    }

    void UiOverlay::retire(const uint32_t id) {
        const auto found = textures_.find(id);
        if (found == textures_.end())
            return;
        Retired retired{found->second, {}};
        retired.inUse.fill(true);
        retired_.push_back(std::move(retired));
        textures_.erase(found);
        // An image that was never uploaded was never sampled either.
        std::erase_if(pending_, [&](const PendingUpload &upload) { return upload.texture == retired_.back().texture; });
    }

    void UiOverlay::stage(const types::UiDrawData &data) {
        if (!available_)
            return;
        for (const types::UiTextureUpload &upload : data.uploads) {
            if (upload.id == 0 || upload.width == 0 || upload.height == 0 ||
                upload.rgbaPixels.size() != static_cast<size_t>(upload.width) * upload.height * 4) {
                LOG_ERROR("ui overlay: ignoring malformed texture upload {}", upload.id);
                continue;
            }
            retire(upload.id);
            auto texture = createTexture(upload.width, upload.height, upload.srgb);
            textures_[upload.id] = texture;
            pending_.push_back({std::move(texture), upload.width, upload.height, upload.rgbaPixels});
        }
        for (const uint32_t id : data.releases)
            if (id != 0)
                retire(id);
    }

    void UiOverlay::reserve(HostBuffer &buffer, const vk::DeviceSize size, const vk::BufferUsageFlags usage) {
        if (buffer.capacity >= size && buffer.mapped != nullptr)
            return;
        vk::DeviceSize capacity = std::max<vk::DeviceSize>(buffer.capacity, 4096);
        while (capacity < size)
            capacity *= 2;
        // The slot's previous submission has finished, so the old buffer is free.
        buffer = {};
        buffer.allocation = util::vulkan::createBuffer(device_, capacity, usage,
            vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
        buffer.capacity = capacity;
        buffer.mapped = buffer.allocation.memory.mapMemory(0, capacity);
    }

    void UiOverlay::recordUploads(vk::raii::CommandBuffer &commandBuffer, Slot &slot) {
        if (pending_.empty())
            return;
        vk::DeviceSize total = 0;
        for (const PendingUpload &upload : pending_)
            total += upload.pixels.size();
        reserve(slot.staging, total, vk::BufferUsageFlagBits::eTransferSrc);

        vk::DeviceSize offset = 0;
        for (const PendingUpload &upload : pending_) {
            std::memcpy(static_cast<std::uint8_t *>(slot.staging.mapped) + offset, upload.pixels.data(),
                        upload.pixels.size());
            const vk::Image image = *upload.texture->image;
            imageBarrier(commandBuffer, image, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                         vk::PipelineStageFlagBits::eTopOfPipe, vk::AccessFlagBits::eNone,
                         vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite);
            const vk::BufferImageCopy region{
                .bufferOffset = offset,
                .bufferRowLength = 0,
                .bufferImageHeight = 0,
                .imageSubresource = {
                    .aspectMask = vk::ImageAspectFlagBits::eColor, .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1,
                },
                .imageOffset = {0, 0, 0},
                .imageExtent = {upload.width, upload.height, 1},
            };
            commandBuffer.copyBufferToImage(*slot.staging.allocation.buffer, image,
                                            vk::ImageLayout::eTransferDstOptimal, region);
            imageBarrier(commandBuffer, image, vk::ImageLayout::eTransferDstOptimal,
                         vk::ImageLayout::eShaderReadOnlyOptimal,
                         vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite,
                         vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead);
            offset += upload.pixels.size();
        }
        pending_.clear();
    }

    void UiOverlay::record(vk::raii::CommandBuffer &commandBuffer, const uint32_t slotIndex,
                           const vk::ImageView colorView, const vk::Extent2D extent,
                           const types::UiDrawData *data) {
        if (!available_)
            return;
        const uint32_t slotNumber = slotIndex % kSlots;
        Slot &slot = slots_[slotNumber];

        // This slot's previous submission is done: it no longer samples
        // anything retired before now.
        for (Retired &retired : retired_)
            retired.inUse[slotNumber] = false;
        std::erase_if(retired_, [](const Retired &retired) {
            return std::ranges::none_of(retired.inUse, [](const bool used) { return used; });
        });

        // Uploads are transfers, so they go before the rendering begins.
        recordUploads(commandBuffer, slot);

        if (data == nullptr || data->empty() || data->indices.empty() || data->vertices.empty() ||
            extent.width == 0 || extent.height == 0 || !(data->scale > 0.0f))
            return;

        const vk::DeviceSize vertexBytes = data->vertices.size() * sizeof(types::UiVertex);
        const vk::DeviceSize indexBytes = data->indices.size() * sizeof(std::uint32_t);
        reserve(slot.vertices, vertexBytes, vk::BufferUsageFlagBits::eVertexBuffer);
        reserve(slot.indices, indexBytes, vk::BufferUsageFlagBits::eIndexBuffer);
        std::memcpy(slot.vertices.mapped, data->vertices.data(), vertexBytes);
        std::memcpy(slot.indices.mapped, data->indices.data(), indexBytes);

        // The scene (and any screen effect) wrote the image; blending reads it.
        const vk::MemoryBarrier colorBarrier{
            .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
            .dstAccessMask = vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite,
        };
        commandBuffer.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
                                      vk::PipelineStageFlagBits::eColorAttachmentOutput,
                                      vk::DependencyFlags{}, colorBarrier, nullptr, nullptr);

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

        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *pipelineHandle_);
        commandBuffer.setViewport(0, vk::Viewport(0.0f, 0.0f, static_cast<float>(extent.width),
                                                  static_cast<float>(extent.height), 0.0f, 1.0f));
        commandBuffer.bindVertexBuffers(0, {*slot.vertices.allocation.buffer}, {vk::DeviceSize{0}});
        commandBuffer.bindIndexBuffer(*slot.indices.allocation.buffer, 0, vk::IndexType::eUint32);
        const bool srgb = format_ == vk::Format::eB8G8R8A8Srgb || format_ == vk::Format::eR8G8B8A8Srgb;
        const UiConstants constants{
            .transform = {data->scale, 2.0f / static_cast<float>(extent.width),
                          2.0f / static_cast<float>(extent.height), srgb ? 1.0f : 0.0f},
        };
        commandBuffer.pushConstants<UiConstants>(
            *layout_, vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment, 0, constants);

        const auto indexCount = static_cast<uint32_t>(data->indices.size());
        const auto white = textures_.find(0);
        uint32_t boundTexture = UINT32_MAX;
        for (const types::UiBatch &batch : data->batches) {
            if (batch.indexCount == 0 || batch.firstIndex >= indexCount ||
                batch.indexCount > indexCount - batch.firstIndex)
                continue;
            // The scissor, clamped to this image (the surface may be rounded differently).
            const int32_t x0 = std::clamp(batch.x, 0, static_cast<int32_t>(extent.width));
            const int32_t y0 = std::clamp(batch.y, 0, static_cast<int32_t>(extent.height));
            const int64_t x1 = std::clamp<int64_t>(static_cast<int64_t>(batch.x) + batch.width, x0, extent.width);
            const int64_t y1 = std::clamp<int64_t>(static_cast<int64_t>(batch.y) + batch.height, y0, extent.height);
            if (x1 <= x0 || y1 <= y0)
                continue;
            commandBuffer.setScissor(0, vk::Rect2D{{x0, y0},
                {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}});
            if (batch.texture != boundTexture) {
                // A texture the UI never uploaded draws as white rather than not at all.
                auto found = textures_.find(batch.texture);
                if (found == textures_.end())
                    found = white;
                commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *layout_, 0,
                                                 *found->second->descriptorSet, {});
                boundTexture = batch.texture;
            }
            commandBuffer.drawIndexed(batch.indexCount, 1, batch.firstIndex, 0, 0);
        }
        commandBuffer.endRendering();
    }
}
