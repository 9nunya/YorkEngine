#include "render/renderer.hxx"
#include "util/logger.hxx"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <utility>
#include <vector>

#include <glm/ext/matrix_clip_space.hpp>
#include <glm/ext/matrix_transform.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include "render/visual_assets.hxx"
#include "types/fragment_material_params.hxx"
#include "types/light.hxx"
#include "util/vulkan.hxx"

namespace york::render {
    Renderer::Renderer(Device &device, Swapchain &swapchain,
        const RenderPipeline &pipeline, types::UniformRegistry &uniformRegistry)
        : device_{device}, swapchain_{swapchain}, pipeline_{pipeline},
        uniformRegistry_{uniformRegistry} {}

    Renderer::~Renderer() {
        // A failed device initialization must not turn into a crash during
        // exception unwinding; the null device has nothing to wait for.
        if (device_.isInitialized())
            device_.getDevice().waitIdle();
    }

    void Renderer::initialize() {
        createShadowResources();
        createUniformResources();
        createCommandPool();
        createDepthResources();
        createCommandBuffers();
        createSyncObjects();
        createRenderFinishedSemaphores();
    }

    void Renderer::createShadowResources() {
        // The shadow map never resizes with the swapchain; it hangs off the
        // pipeline's depth format.
        shadowMap_ = std::make_unique<ShadowMap>(device_, pipeline_.getDepthFormat());
    }

    void Renderer::createDepthResources() {
        if (swapchain_.getExtent().width == 0 || swapchain_.getExtent().height == 0) {
            // A minimized window has nothing worth rendering into; drawFrame
            // still finds a null depth buffer if it ever runs against an
            // empty extent, which also means no attachments were used.
            depthBuffer_.reset();
            return;
        }
        depthBuffer_ = std::make_unique<DepthBuffer>(
            device_, swapchain_.getExtent(), pipeline_.getDepthFormat());
    }

    void Renderer::createCommandPool() {
        vk::CommandPoolCreateInfo createInfo;
        createInfo.queueFamilyIndex = device_.findGraphicsQueueFamilyIndex();
        createInfo.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer;
        commandPool_ = device_.getDevice().createCommandPool(createInfo);
    }

    void Renderer::createUniformResources() {
        const auto mfTimesUbCount =
            static_cast<uint32_t>
        (maxFramesInFlight * uniformRegistry_.getUniformBuffers().size());
        const std::array poolSizes{
            vk::DescriptorPoolSize{
                .type = vk::DescriptorType::eUniformBuffer,
                .descriptorCount = mfTimesUbCount
            },
            // binding 1 of set 0: one shadow depth sampler per frame slot.
            vk::DescriptorPoolSize{
                .type = vk::DescriptorType::eCombinedImageSampler,
                .descriptorCount = maxFramesInFlight
            },
        };
        const vk::DescriptorPoolCreateInfo poolInfo{
            .flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
            .maxSets = maxFramesInFlight,
            .poolSizeCount = static_cast<uint32_t>(poolSizes.size()),
            .pPoolSizes = poolSizes.data()
        };
        descriptorPool_ = device_.getDevice().createDescriptorPool(poolInfo);

        const std::vector<vk::DescriptorSetLayout> layouts(
            maxFramesInFlight, *pipeline_.getDescriptorSetLayout());
        const vk::DescriptorSetAllocateInfo setInfo{
            .descriptorPool = *descriptorPool_,
            .descriptorSetCount = maxFramesInFlight,
            .pSetLayouts = layouts.data()
        };
        descriptorSets_ = device_.getDevice().allocateDescriptorSets(setInfo);

        for (const auto &uniformPtr : uniformRegistry_.getUniformBuffers())
            uniformPtr->createFrameBuffers(device_,
                maxFramesInFlight);

        for (uint32_t frame = 0; frame < maxFramesInFlight; ++frame) {
            for (const auto &uniform : uniformRegistry_.getUniformBuffers()) {
                const vk::DescriptorBufferInfo bufferInfo{
                    .buffer = uniform->bufferForFrame(frame),
                    .offset = 0,
                    .range = uniform->byteSize()
                };

                const std::array writes{
                    vk::WriteDescriptorSet{
                        .dstSet = *descriptorSets_[frame],
                        .dstBinding = uniform->meta().binding,
                        .dstArrayElement = 0,
                        .descriptorCount = 1,
                        .descriptorType = vk::DescriptorType::eUniformBuffer,
                        .pBufferInfo = &bufferInfo
                    }
                };
                device_.getDevice().updateDescriptorSets(writes, {});
            }
        }

        // binding 1: the shadow depth map. The image never
        // reallocates after this, so one write covers every frame.
        const vk::DescriptorImageInfo shadowInfo{
            .sampler = *shadowMap_->sampler(),
            .imageView = shadowMap_->view(),
            .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        };
        for (uint32_t frame = 0; frame < maxFramesInFlight; ++frame) {
            const vk::WriteDescriptorSet write{
                .dstSet = *descriptorSets_[frame],
                .dstBinding = 1,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                .pImageInfo = &shadowInfo,
            };
            device_.getDevice().updateDescriptorSets(write, {});
        }
    }

    void Renderer::createCommandBuffers() {
        vk::CommandBufferAllocateInfo allocateInfo;
        allocateInfo.commandPool = commandPool_;
        allocateInfo.level = vk::CommandBufferLevel::ePrimary;
        allocateInfo.commandBufferCount = maxFramesInFlight;

        auto allocatedBuffers = device_.getDevice().allocateCommandBuffers(allocateInfo);
        commandBuffers_.reserve(allocatedBuffers.size());
        for (auto &allocatedBuffer : allocatedBuffers)
            commandBuffers_.emplace_back(std::move(allocatedBuffer));
    }

    void Renderer::createSyncObjects() {
        vk::SemaphoreCreateInfo semaphoreCreateInfo;
        vk::FenceCreateInfo fenceCreateInfo;
        fenceCreateInfo.flags = vk::FenceCreateFlagBits::eSignaled;

        imageAvailableSemaphores_.reserve(maxFramesInFlight);
        inFlightFences_.reserve(maxFramesInFlight);
        for (uint32_t frame = 0; frame < maxFramesInFlight; ++frame) {
            imageAvailableSemaphores_.emplace_back(device_.getDevice().createSemaphore(semaphoreCreateInfo));
            inFlightFences_.emplace_back(device_.getDevice().createFence(fenceCreateInfo));
        }
    }

    void Renderer::createRenderFinishedSemaphores() {
        vk::SemaphoreCreateInfo semaphoreCreateInfo;
        // The number of semaphores follows the number of swapchain images, so
        // they have to be rebuilt whenever the swapchain is.
        renderFinishedSemaphores_.clear();
        renderFinishedSemaphores_.reserve(swapchain_.getImageCount());
        for (uint32_t image = 0; image < swapchain_.getImageCount(); ++image)
            renderFinishedSemaphores_.emplace_back(device_.getDevice().createSemaphore(semaphoreCreateInfo));
    }

    void Renderer::transitionImageLayout(vk::raii::CommandBuffer &commandBuffer,
                                         vk::Image image,
                                         const vk::ImageAspectFlags aspectMask,
                                         vk::ImageLayout oldLayout,
                                         vk::ImageLayout newLayout,
                                         vk::PipelineStageFlags srcStageMask,
                                         vk::AccessFlags srcAccessMask,
                                         vk::PipelineStageFlags dstStageMask,
                                         vk::AccessFlags dstAccessMask) {
        vk::ImageMemoryBarrier barrier{
            .srcAccessMask = srcAccessMask,
            .dstAccessMask = dstAccessMask,
            .oldLayout = oldLayout,
            .newLayout = newLayout,
            .srcQueueFamilyIndex = vk::QueueFamilyIgnored,
            .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
            .image = image,
            .subresourceRange = {
                .aspectMask = aspectMask,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            }
        };

        commandBuffer.pipelineBarrier(srcStageMask, dstStageMask, vk::DependencyFlags{},
                                      nullptr, nullptr, barrier);
    }

    void Renderer::updateFrameUniforms(const uint32_t frameIndex, const RenderFrame &frame) {
        if (frame.lights.size() > types::kMaxFrameLights)
            throw std::length_error("render frame exceeds the supported light limit");

        FrameUniforms frameUniforms{};
        frameUniforms.view = frame.camera.view;
        frameUniforms.projection = frame.camera.projection;
        frameUniforms.cameraPosition = glm::vec4{glm::vec3{glm::inverse(frame.camera.view)[3]}, 1.0f};
        frameUniforms.ambientColor = glm::vec4{frame.ambientColor, 1.0f};
        frameUniforms.counts.x = static_cast<uint32_t>(frame.lights.size());
        frameUniforms.counts.z = pipeline_.getColorFormat() == vk::Format::eB8G8R8A8Srgb ||
                                 pipeline_.getColorFormat() == vk::Format::eR8G8B8A8Srgb
            ? 1u : 0u;

        const auto normalizeOr = [](const glm::vec3 value, const glm::vec3 fallback) {
            return glm::length(value) > 1.0e-6f ? glm::normalize(value) : fallback;
        };
        std::optional<size_t> shadowLightIndex;
        for (size_t index = 0; index < frame.lights.size(); ++index) {
            const types::Light &light = frame.lights[index];
            const glm::vec3 direction = light.type == types::LightType::Directional
                ? normalizeOr(light.directionToLight, {0.0f, 1.0f, 0.0f})
                : normalizeOr(light.spotDirection, {0.0f, -1.0f, 0.0f});
            auto &gpuLight = frameUniforms.lights[index];
            gpuLight.positionType = glm::vec4{
                light.position, static_cast<float>(light.type)};
            gpuLight.directionRange = glm::vec4{
                direction, light.type == types::LightType::Directional ? 0.0f : light.range};
            gpuLight.colorIntensity = glm::vec4{light.color, light.intensity};
            gpuLight.spotAndShadow = glm::vec4{
                light.innerConeCos, light.outerConeCos, light.castsShadows ? 1.0f : 0.0f, 0.0f};
            if (!shadowLightIndex && light.type == types::LightType::Directional && light.castsShadows)
                shadowLightIndex = index;
        }

        if (shadowLightIndex) {
            const types::Light &keyLight = frame.lights[*shadowLightIndex];
            const glm::vec3 direction = normalizeOr(keyLight.directionToLight, {0.0f, 1.0f, 0.0f});
            const float shadowRadius = std::max(keyLight.shadowRadius, 0.1f);
            const float distance = std::max(keyLight.distance, shadowRadius + 0.1f);
            const glm::vec3 eye = direction * distance;
            const glm::vec3 up = std::abs(direction.y) > 0.99f
                ? glm::vec3{1.0f, 0.0f, 0.0f}
                : glm::vec3{0.0f, 1.0f, 0.0f};
            const glm::mat4 lightView = glm::lookAtRH(eye, glm::vec3{0.0f}, up);
            const float nearPlane = std::max(0.01f, distance - shadowRadius * 1.5f);
            const float farPlane = distance + shadowRadius * 1.5f;
            frameUniforms.lightViewProj = glm::orthoRH_ZO(
                -shadowRadius, shadowRadius, -shadowRadius, shadowRadius,
                nearPlane, farPlane) * lightView;
            frameUniforms.counts.y = static_cast<uint32_t>(*shadowLightIndex + 1);
        }

        const auto uniformBuffers = uniformRegistry_.getUniformBuffers<FrameUniforms>();
        if (uniformBuffers.empty())
            throw std::logic_error("FrameUniforms must be registered before renderer initialization");
        uniformBuffers.front()->setData(frameUniforms);
        uniformBuffers.front()->upload(frameIndex);
    }

    void Renderer::recordCommandBuffer(const uint32_t frameIndex,
                                       const uint32_t imageIndex,
                                       const VisualAssets &assets,
                                       const RenderFrame &frame) {
        auto &commandBuffer = commandBuffers_[frameIndex];
        commandBuffer.reset();

        vk::CommandBufferBeginInfo beginInfo;
        beginInfo.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
        commandBuffer.begin(beginInfo);

        const auto extent = swapchain_.getExtent();
        const vk::Image image = swapchain_.getImages()[imageIndex];
        const vk::ImageView imageView = swapchain_.getImageViews()[imageIndex];

        // The light-space shadow pass runs first: its depth image is sampled
        // by the scene pass, wherever that one draws.
        recordShadowPass(commandBuffer, frameIndex, assets, frame);

        if (viewportExtent_) {
            // Offscreen mode: scene into this slot's target, then the window
            // pass that only carries the overlay (which samples the target).
            if (const RenderTarget *target = viewportSlots_[frameIndex].target.get()) {
                recordScenePass(commandBuffer, frameIndex, target->image(), target->view(),
                                target->extent(), target->depth(), assets, frame);
                transitionImageLayout(commandBuffer, target->image(), vk::ImageAspectFlagBits::eColor,
                                      vk::ImageLayout::eColorAttachmentOptimal,
                                      vk::ImageLayout::eShaderReadOnlyOptimal,
                                      vk::PipelineStageFlagBits::eColorAttachmentOutput,
                                      vk::AccessFlagBits::eColorAttachmentWrite,
                                      vk::PipelineStageFlagBits::eFragmentShader,
                                      vk::AccessFlagBits::eShaderRead);
            }

            transitionImageLayout(commandBuffer, image, vk::ImageAspectFlagBits::eColor,
                                  vk::ImageLayout::eUndefined,
                                  vk::ImageLayout::eColorAttachmentOptimal,
                                  vk::PipelineStageFlagBits::eColorAttachmentOutput,
                                  vk::AccessFlagBits::eNone,
                                  vk::PipelineStageFlagBits::eColorAttachmentOutput,
                                  vk::AccessFlagBits::eColorAttachmentWrite);
            recordOverlayPass(commandBuffer, frameIndex, imageView, extent);
        } else {
            recordScenePass(commandBuffer, frameIndex, image, imageView,
                            extent, *depthBuffer_, assets, frame);
        }

        // The presentation engine reads the image, so it has to be handed
        // over in the present layout before the frame is submitted.
        transitionImageLayout(commandBuffer, image, vk::ImageAspectFlagBits::eColor,
                              vk::ImageLayout::eColorAttachmentOptimal,
                              vk::ImageLayout::ePresentSrcKHR,
                              vk::PipelineStageFlagBits::eColorAttachmentOutput,
                              vk::AccessFlagBits::eColorAttachmentWrite,
                              vk::PipelineStageFlagBits::eBottomOfPipe,
                              vk::AccessFlagBits::eNone);

        commandBuffer.end();
    }

    void Renderer::recordScenePass(vk::raii::CommandBuffer &commandBuffer,
                                   const uint32_t frameIndex,
                                   const vk::Image colorImage,
                                   const vk::ImageView colorView,
                                   const vk::Extent2D extent,
                                   const DepthBuffer &depthBuffer,
                                   const VisualAssets &assets,
                                   const RenderFrame &frame) {
        constexpr vk::ClearValue clearValue{
            .color = {.float32 = std::array<float, 4>{0.05f, 0.05f, 0.08f, 1.0f}}
        };

        // Dynamic rendering does not transition the colour attachment for the
        // application: the image has to be in COLOR_ATTACHMENT_OPTIMAL before
        // beginRendering is called. The old contents are discarded, which
        // costs nothing because the attachment is cleared anyway. The source
        // stages cover both earlier users of the image: a swapchain image is
        // released by the acquire semaphore wait at colour output, and a
        // viewport target was last sampled by an overlay fragment shader.
        transitionImageLayout(commandBuffer, colorImage, vk::ImageAspectFlagBits::eColor,
                              vk::ImageLayout::eUndefined,
                              vk::ImageLayout::eColorAttachmentOptimal,
                              vk::PipelineStageFlagBits::eColorAttachmentOutput |
                              vk::PipelineStageFlagBits::eFragmentShader,
                              vk::AccessFlagBits::eNone,
                              vk::PipelineStageFlagBits::eColorAttachmentOutput,
                              vk::AccessFlagBits::eColorAttachmentWrite);

        // The depth attachment is cleared each frame, so old contents are
        // discardable. The window depth buffer is shared by both frame slots,
        // so the clear has to wait for the previous frame's depth tests.
        transitionImageLayout(commandBuffer, depthBuffer.image(), vk::ImageAspectFlagBits::eDepth,
                              vk::ImageLayout::eUndefined,
                              vk::ImageLayout::eDepthStencilAttachmentOptimal,
                              vk::PipelineStageFlagBits::eLateFragmentTests,
                              vk::AccessFlagBits::eDepthStencilAttachmentWrite,
                              vk::PipelineStageFlagBits::eEarlyFragmentTests,
                              vk::AccessFlagBits::eDepthStencilAttachmentRead |
                              vk::AccessFlagBits::eDepthStencilAttachmentWrite);

        vk::RenderingAttachmentInfo colorAttachment;
        colorAttachment.imageView = colorView;
        colorAttachment.imageLayout =
            vk::ImageLayout::eColorAttachmentOptimal;
        colorAttachment.loadOp = vk::AttachmentLoadOp::eClear;
        colorAttachment.storeOp = vk::AttachmentStoreOp::eStore;
        colorAttachment.clearValue = clearValue;

        vk::RenderingAttachmentInfo depthAttachment;
        depthAttachment.imageView = depthBuffer.view();
        depthAttachment.imageLayout = vk::ImageLayout::eDepthStencilAttachmentOptimal;
        depthAttachment.loadOp = vk::AttachmentLoadOp::eClear;
        // Depth is never read back, so retaining it after the pass buys nothing.
        depthAttachment.storeOp = vk::AttachmentStoreOp::eDontCare;
        depthAttachment.clearValue = {.depthStencil = {.depth = 1.0f, .stencil = 0}};

        vk::RenderingInfo renderingInfo;
        renderingInfo.renderArea = {{0, 0}, extent};
        renderingInfo.layerCount = 1;
        renderingInfo.colorAttachmentCount = 1;
        renderingInfo.pColorAttachments = &colorAttachment;
        renderingInfo.pDepthAttachment = &depthAttachment;

        commandBuffer.beginRendering(renderingInfo);

        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline_.getPipeline());

        const std::array sets{
            *descriptorSets_[frameIndex]
        };

        commandBuffer.bindDescriptorSets(
            vk::PipelineBindPoint::eGraphics,
            *pipeline_.getPipelineLayout(),
            0,
            sets,
            {});

        // Negative-height viewport keeps +Y up in clip space, the same for the
        // window and for offscreen targets.
        const vk::Viewport viewport(0.0f,
            static_cast<float>(extent.height),
            static_cast<float>(extent.width),
            -static_cast<float>(extent.height),
            0.0f, 1.0f);
        const vk::Rect2D scissor{{0, 0}, extent};
        commandBuffer.setViewport(0, viewport);
        commandBuffer.setScissor(0, scissor);

        drawSceneObjects(commandBuffer, assets, frame, *pipeline_.getPipelineLayout(),
                         true, false, false, pipeline_);
        drawSceneObjects(commandBuffer, assets, frame, *pipeline_.getPipelineLayout(),
                         true, true, false, pipeline_);

        commandBuffer.endRendering();
    }

    void Renderer::recordOverlayPass(vk::raii::CommandBuffer &commandBuffer,
                                     const uint32_t frameIndex,
                                     const vk::ImageView swapchainView,
                                     const vk::Extent2D extent) {
        constexpr vk::ClearValue clearValue{
            .color = {.float32 = std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}}
        };

        vk::RenderingAttachmentInfo colorAttachment;
        colorAttachment.imageView = swapchainView;
        colorAttachment.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
        colorAttachment.loadOp = vk::AttachmentLoadOp::eClear;
        colorAttachment.storeOp = vk::AttachmentStoreOp::eStore;
        colorAttachment.clearValue = clearValue;

        // UI only: no depth attachment, so overlay pipelines are built with a
        // colour format and nothing else.
        vk::RenderingInfo renderingInfo;
        renderingInfo.renderArea = {{0, 0}, extent};
        renderingInfo.layerCount = 1;
        renderingInfo.colorAttachmentCount = 1;
        renderingInfo.pColorAttachments = &colorAttachment;

        commandBuffer.beginRendering(renderingInfo);

        if (overlayRecorder_) {
            // UI renderers use a top-left origin, so this pass keeps the
            // ordinary positive-height viewport.
            const vk::Viewport viewport(0.0f, 0.0f,
                static_cast<float>(extent.width),
                static_cast<float>(extent.height),
                0.0f, 1.0f);
            const vk::Rect2D scissor{{0, 0}, extent};
            commandBuffer.setViewport(0, viewport);
            commandBuffer.setScissor(0, scissor);

            OverlayContext context{
                .frameIndex = frameIndex,
                .windowExtent = extent,
            };
            const ViewportSlot &slot = viewportSlots_[frameIndex];
            if (slot.target) {
                context.viewport = ViewportImage{
                    .view = slot.target->view(),
                    .sampler = *slot.target->sampler(),
                    .extent = slot.target->extent(),
                    .generation = slot.generation,
                };
            }
            overlayRecorder_(commandBuffer, context);
        }

        commandBuffer.endRendering();
    }

    void Renderer::syncViewportTarget(const uint32_t frameIndex) {
        ViewportSlot &slot = viewportSlots_[frameIndex];
        const bool wantsTarget = viewportExtent_ &&
            viewportExtent_->width > 0 && viewportExtent_->height > 0;
        if (!wantsTarget) {
            // The slot's fence has signalled, so nothing on the GPU still
            // reads the old image.
            slot.target.reset();
            return;
        }
        if (slot.target && slot.target->extent() == *viewportExtent_)
            return;

        slot.target.reset();
        slot.target = std::make_unique<RenderTarget>(
            device_, *viewportExtent_, pipeline_.getColorFormat(), pipeline_.getDepthFormat());
        slot.generation = nextViewportGeneration_++;
    }

    void Renderer::setViewportExtent(const std::optional<vk::Extent2D> extent) {
        viewportExtent_ = extent;
        if (!viewportExtent_)
            lastViewportFrame_.reset();
    }

    void Renderer::setOverlay(OverlayRecorder recorder) {
        overlayRecorder_ = std::move(recorder);
    }

    CapturedImage Renderer::captureViewport() {
        if (!lastViewportFrame_)
            throw std::logic_error("no frame has been rendered into a viewport target yet");

        const uint32_t frameIndex = *lastViewportFrame_;
        if (device_.getDevice().waitForFences(*inFlightFences_[frameIndex], true, UINT64_MAX) !=
            vk::Result::eSuccess)
            throw std::runtime_error("waiting for the viewport frame failed");

        const RenderTarget *target = viewportSlots_[frameIndex].target.get();
        if (target == nullptr)
            throw std::logic_error("the viewport target was released before it could be captured");

        const vk::Format format = target->format();
        switch (format) {
            case vk::Format::eB8G8R8A8Srgb:
            case vk::Format::eB8G8R8A8Unorm:
            case vk::Format::eR8G8B8A8Srgb:
            case vk::Format::eR8G8B8A8Unorm:
                break;
            default:
                throw std::runtime_error("viewport capture only supports 8-bit RGBA/BGRA targets, got " +
                                         vk::to_string(format));
        }

        const vk::Extent2D extent = target->extent();
        const vk::DeviceSize byteSize = static_cast<vk::DeviceSize>(extent.width) * extent.height * 4;
        auto readback = util::vulkan::createBuffer(
            device_, byteSize, vk::BufferUsageFlagBits::eTransferDst,
            vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);

        // The renderer's own pool is on the graphics family, which owns the
        // target; the transient pool may sit on a separate transfer family.
        vk::CommandBufferAllocateInfo allocateInfo;
        allocateInfo.commandPool = commandPool_;
        allocateInfo.level = vk::CommandBufferLevel::ePrimary;
        allocateInfo.commandBufferCount = 1;
        auto commandBuffers = device_.getDevice().allocateCommandBuffers(allocateInfo);
        auto &commandBuffer = commandBuffers.front();

        vk::CommandBufferBeginInfo beginInfo;
        beginInfo.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
        commandBuffer.begin(beginInfo);

        transitionImageLayout(commandBuffer, target->image(), vk::ImageAspectFlagBits::eColor,
                              vk::ImageLayout::eShaderReadOnlyOptimal,
                              vk::ImageLayout::eTransferSrcOptimal,
                              vk::PipelineStageFlagBits::eFragmentShader,
                              vk::AccessFlagBits::eShaderRead,
                              vk::PipelineStageFlagBits::eTransfer,
                              vk::AccessFlagBits::eTransferRead);

        const vk::BufferImageCopy region{
            .bufferOffset = 0,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource = {
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {extent.width, extent.height, 1},
        };
        commandBuffer.copyImageToBuffer(target->image(), vk::ImageLayout::eTransferSrcOptimal,
                                        *readback.buffer, region);

        // Put the image back where the next overlay pass expects it.
        transitionImageLayout(commandBuffer, target->image(), vk::ImageAspectFlagBits::eColor,
                              vk::ImageLayout::eTransferSrcOptimal,
                              vk::ImageLayout::eShaderReadOnlyOptimal,
                              vk::PipelineStageFlagBits::eTransfer,
                              vk::AccessFlagBits::eTransferRead,
                              vk::PipelineStageFlagBits::eFragmentShader,
                              vk::AccessFlagBits::eShaderRead);

        // Make the copied bytes visible to the host read below.
        const vk::BufferMemoryBarrier hostBarrier{
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = vk::AccessFlagBits::eHostRead,
            .srcQueueFamilyIndex = vk::QueueFamilyIgnored,
            .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
            .buffer = *readback.buffer,
            .offset = 0,
            .size = byteSize,
        };
        commandBuffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                                      vk::PipelineStageFlagBits::eHost,
                                      vk::DependencyFlags{}, nullptr, hostBarrier, nullptr);
        commandBuffer.end();

        const vk::raii::Fence fence = device_.getDevice().createFence({});
        const vk::CommandBuffer rawCommandBuffer = *commandBuffer;
        vk::SubmitInfo submitInfo;
        submitInfo.commandBufferCount = 1;
        submitInfo.pCommandBuffers = &rawCommandBuffer;
        device_.getQueue().submit(submitInfo, *fence);
        if (device_.getDevice().waitForFences(*fence, true, UINT64_MAX) != vk::Result::eSuccess)
            throw std::runtime_error("waiting for the viewport capture failed");

        CapturedImage captured{
            .extent = extent,
            .format = format,
            .pixels = std::vector<uint8_t>(static_cast<size_t>(byteSize)),
        };
        void *mapped = readback.memory.mapMemory(0, byteSize);
        std::memcpy(captured.pixels.data(), mapped, captured.pixels.size());
        readback.memory.unmapMemory();
        return captured;
    }

    void Renderer::drawSceneObjects(vk::raii::CommandBuffer &commandBuffer,
                                    const VisualAssets &assets,
                                    const RenderFrame &frame,
                                    const vk::PipelineLayout &pipelineLayout,
                                    const bool bindMaterials,
                                    const bool transparentPass,
                                    const bool shadowPass,
                                    const RenderPipeline &pipeline) {
        for (const RenderItem &item : frame.items) {
            if (!item.visible)
                continue;

            const auto &mesh = assets.mesh(item.mesh);
            const auto &geometry = mesh.geometry();
            const vk::Buffer vertexBuffer = geometry.getVertexBuffer();
            constexpr vk::DeviceSize vertexOffset = 0;
            commandBuffer.bindVertexBuffers(0, vertexBuffer, vertexOffset);
            commandBuffer.bindIndexBuffer(
                geometry.getIndexBuffer(), 0, vk::IndexType::eUint32);
            if (shadowPass) {
                commandBuffer.pushConstants(
                    pipelineLayout,
                    vk::ShaderStageFlagBits::eVertex,
                    0,
                    sizeof(item.worldTransform),
                    &item.worldTransform);
            } else {
                struct ObjectConstants {
                    glm::mat4 model;
                    glm::vec4 color;
                } constants{item.worldTransform, item.color};
                commandBuffer.pushConstants(
                    pipelineLayout,
                    vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                    0,
                    sizeof(constants),
                    &constants);
            }

            for (const auto &primitive : mesh.primitives()) {
                if (bindMaterials) {
                    const std::optional<MaterialId> materialId = item.materialOverride
                        ? item.materialOverride
                        : primitive.materialIndex
                        ? std::optional<MaterialId>{MaterialId{static_cast<uint64_t>(*primitive.materialIndex) + 1}}
                        : std::nullopt;
                    const bool isTransparent = materialId &&
                        assets.material(*materialId).alphaMode == types::MaterialAlphaMode::Blend;
                    if (shadowPass && isTransparent)
                        continue;
                    if (isTransparent != transparentPass)
                        continue;
                    const vk::DescriptorSet materialSet = materialId
                        ? assets.materialDescriptorSet(*materialId)
                        : assets.fallbackDescriptorSet();
                    const std::array materialSets{materialSet};
                    commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics,
                        shadowPass ? pipeline.getShadowPipeline()
                        : isTransparent ? pipeline.getTransparentPipeline()
                                        : pipeline.getPipeline());
                    commandBuffer.bindDescriptorSets(
                        vk::PipelineBindPoint::eGraphics,
                        pipelineLayout,
                        1,
                        materialSets,
                        {});
                } else {
                    commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics,
                                               pipeline.getShadowPipeline());
                }

                commandBuffer.drawIndexed(
                    primitive.indexCount,
                    1,
                    primitive.firstIndex,
                    0,
                    0);
            }
        }
    }

    void Renderer::recordShadowPass(vk::raii::CommandBuffer &commandBuffer,
                                    const uint32_t frameIndex,
                                    const VisualAssets &assets,
                                    const RenderFrame &frame) {
        const vk::ImageAspectFlags depthAspect = vk::ImageAspectFlagBits::eDepth;
        // First frame starts from UNDEFINED; later frames resume from the
        // shader-read layout left behind by the previous main pass.
        const vk::ImageLayout oldLayout = shadowReadLayoutValid_
            ? vk::ImageLayout::eShaderReadOnlyOptimal
            : vk::ImageLayout::eUndefined;
        const vk::PipelineStageFlags srcStage = shadowReadLayoutValid_
            ? vk::PipelineStageFlagBits::eFragmentShader
            : vk::PipelineStageFlagBits::eTopOfPipe;
        const vk::AccessFlags srcAccess = shadowReadLayoutValid_
            ? vk::AccessFlagBits::eShaderRead
            : vk::AccessFlagBits::eNone;

        transitionImageLayout(commandBuffer, shadowMap_->image(), depthAspect,
                              oldLayout,
                              vk::ImageLayout::eDepthStencilAttachmentOptimal,
                              srcStage, srcAccess,
                              vk::PipelineStageFlagBits::eEarlyFragmentTests,
                              vk::AccessFlagBits::eDepthStencilAttachmentWrite);

        vk::RenderingAttachmentInfo depthAttachment;
        depthAttachment.imageView = shadowMap_->view();
        depthAttachment.imageLayout = vk::ImageLayout::eDepthStencilAttachmentOptimal;
        depthAttachment.loadOp = vk::AttachmentLoadOp::eClear;
        // Store so the main pass can sample the written depth values.
        depthAttachment.storeOp = vk::AttachmentStoreOp::eStore;
        depthAttachment.clearValue = {.depthStencil = {.depth = 1.0f, .stencil = 0}};

        const vk::Extent2D shadowExtent = shadowMap_->extent();
        vk::RenderingInfo renderingInfo;
        renderingInfo.renderArea = {{0, 0}, shadowExtent};
        renderingInfo.layerCount = 1;
        // A depth-only pass: no color attachments at all.
        renderingInfo.colorAttachmentCount = 0;
        renderingInfo.pColorAttachments = nullptr;
        renderingInfo.pDepthAttachment = &depthAttachment;

        commandBuffer.beginRendering(renderingInfo);

        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline_.getShadowPipeline());

        // The shadow program layout carries only set 0 (the frame UBO).
        const std::array sets{
            *descriptorSets_[frameIndex]
        };
        commandBuffer.bindDescriptorSets(
            vk::PipelineBindPoint::eGraphics,
            *pipeline_.getShadowPipelineLayout(),
            0,
            sets,
            {});

        // Negative-height viewport, same convention as the swapchain pass.
        // The fragment shader accounts for this when mapping light-space Y to
        // shadow-map texture coordinates.
        const vk::Viewport viewport(0.0f,
            static_cast<float>(shadowExtent.height),
            static_cast<float>(shadowExtent.width),
            -static_cast<float>(shadowExtent.height),
            0.0f, 1.0f);
        const vk::Rect2D scissor{{0, 0}, shadowExtent};
        commandBuffer.setViewport(0, viewport);
        commandBuffer.setScissor(0, scissor);

        drawSceneObjects(commandBuffer, assets, frame, *pipeline_.getShadowPipelineLayout(),
                         true, false, true, pipeline_);

        commandBuffer.endRendering();

        // Hand the map to the fragment shader of the main pass.
        transitionImageLayout(commandBuffer, shadowMap_->image(), depthAspect,
                              vk::ImageLayout::eDepthStencilAttachmentOptimal,
                              vk::ImageLayout::eShaderReadOnlyOptimal,
                              vk::PipelineStageFlagBits::eLateFragmentTests,
                              vk::AccessFlagBits::eDepthStencilAttachmentWrite,
                              vk::PipelineStageFlagBits::eFragmentShader,
                              vk::AccessFlagBits::eShaderRead);
        shadowReadLayoutValid_ = true;
    }

    void Renderer::drawFrame(const VisualAssets &assets, const RenderFrame &frame) {
        if (frame.lights.size() > types::kMaxFrameLights)
            throw std::length_error("render frame exceeds the supported light limit");

        // The fence of this frame slot guards two things: the command buffer
        // that is about to be re-recorded, and the acquire semaphore that is
        // about to be signalled again. Both need the previous submission of
        // this slot to have finished, so the wait has to happen before the
        // acquire.
        const vk::Fence inFlightFence = *inFlightFences_[currentFrame_];
        if (device_.getDevice().waitForFences(inFlightFence, true, UINT64_MAX) != vk::Result::eSuccess) {
            LOG_ERROR("waiting for the in-flight fence failed");
            return;
        }

        // get the available image sephamore and pass it to the swapchain to get free next image
        const vk::Semaphore imageAvailableSemaphore = *imageAvailableSemaphores_[currentFrame_];
        const auto acquireResult = swapchain_.getSwapchain().acquireNextImage(
            UINT64_MAX, imageAvailableSemaphore);

        // The image index is undefined when the acquire did not succeed, so
        // the result has to be looked at before the index is used.
        if (acquireResult.result == vk::Result::eErrorOutOfDateKHR) {
            LOG_INFO("swapchain is out of date, rebuilding it");
            recreate();
            return;
        }
        if (acquireResult.result == vk::Result::eSuboptimalKHR) {
            LOG_INFO("swapchain is suboptimal, recommending rebuild");
            recommendRebuild_ = true;
        }
        if (acquireResult.result != vk::Result::eSuccess &&
            acquireResult.result != vk::Result::eSuboptimalKHR)
            throw std::runtime_error("failed to acquire a swapchain image: " +
                                     vk::to_string(acquireResult.result));

        const uint32_t imageIndex = acquireResult.value;

        // The command buffer is recorded per frame. A buffer that was
        // recorded with the one-time-submit flag may only be submitted once,
        // and the framebuffers it refers to change when the swapchain is
        // recreated.
        // This frame slot's fence has completed, so its camera buffer is safe to update.
        updateFrameUniforms(currentFrame_, frame);
        syncViewportTarget(currentFrame_);
        recordCommandBuffer(currentFrame_, imageIndex, assets, frame);

        // The fence is only reset once the submission is guaranteed to
        // follow, otherwise an early return would leave it unsignaled and
        // the next frame would wait for it forever.
        device_.getDevice().resetFences(inFlightFence);

        const vk::Semaphore renderFinishedSemaphore = *renderFinishedSemaphores_[imageIndex];
        constexpr vk::PipelineStageFlags waitStage = vk::PipelineStageFlagBits::eColorAttachmentOutput;
        const vk::CommandBuffer commandBuffer = *commandBuffers_[currentFrame_];
        vk::SubmitInfo submitInfo;
        submitInfo.waitSemaphoreCount = 1;
        submitInfo.pWaitSemaphores = &imageAvailableSemaphore;
        submitInfo.pWaitDstStageMask = &waitStage;
        submitInfo.commandBufferCount = 1;
        submitInfo.pCommandBuffers = &commandBuffer;
        submitInfo.signalSemaphoreCount = 1;
        submitInfo.pSignalSemaphores = &renderFinishedSemaphore;
        device_.getQueue().submit(submitInfo, inFlightFence);
        if (viewportSlots_[currentFrame_].target)
            lastViewportFrame_ = currentFrame_;

        const vk::SwapchainKHR swapchain = *swapchain_.getSwapchain();
        vk::PresentInfoKHR presentInfo;
        presentInfo.waitSemaphoreCount = 1;
        presentInfo.pWaitSemaphores = &renderFinishedSemaphore;
        presentInfo.swapchainCount = 1;
        presentInfo.pSwapchains = &swapchain;
        presentInfo.pImageIndices = &imageIndex;
        const vk::Result presentResult = device_.getQueue().presentKHR(presentInfo);

        if (presentResult == vk::Result::eErrorOutOfDateKHR ||
            presentResult == vk::Result::eSuboptimalKHR || recommendRebuild_) {
            LOG_INFO("swapchain went out of date during the present, rebuilding it");
            recreate();
            return;
        }
        if (presentResult != vk::Result::eSuccess)
            throw std::runtime_error("failed to present the rendered frame: " +
                                     vk::to_string(presentResult));

        currentFrame_ = (currentFrame_ + 1) % maxFramesInFlight;
    }

    void Renderer::recreate() {
        // The swapchain rebuild waits for the device to go idle, which is
        // what makes it safe to throw the old render-finished semaphores
        // away and to hand out fresh image views.
        swapchain_.recreate();
        createDepthResources();
        createRenderFinishedSemaphores();

        // we rebuilt bruh
        recommendRebuild_ = false;
    }
}
