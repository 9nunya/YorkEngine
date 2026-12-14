#include "render/swapchain.hxx"
#include "util/logger.hxx"

#include <algorithm>
#include <cstdlib>
#include <stdexcept>
#include <vector>

namespace york::render {
    Swapchain::Swapchain(Device &device)
        : device_(device) {}

    Swapchain::~Swapchain() {
        // Initialization may have failed before a logical device existed. In
        // that case there is no swapchain to drain and waitIdle would dispatch
        // through a null Vulkan handle.
        if (!device_.isInitialized())
            return;
        device_.getDevice().waitIdle();
        destroy();
    }

    void Swapchain::presentClear(const std::array<float, 4> &linearColor) {
        if (!device_.isInitialized() || imageViews_.empty())
            return;
        try {
            const vk::raii::Device &device = device_.getDevice();
            vk::raii::CommandPool pool{device, vk::CommandPoolCreateInfo{
                .flags = vk::CommandPoolCreateFlagBits::eTransient,
                .queueFamilyIndex = device_.findGraphicsQueueFamilyIndex()}};
            vk::raii::CommandBuffers buffers{device, vk::CommandBufferAllocateInfo{
                .commandPool = *pool, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1}};
            vk::raii::CommandBuffer &commandBuffer = buffers.front();
            vk::raii::Semaphore acquired{device, vk::SemaphoreCreateInfo{}};
            vk::raii::Semaphore rendered{device, vk::SemaphoreCreateInfo{}};

            const auto next = swapchain_.acquireNextImage(UINT64_MAX, *acquired);
            if (next.result != vk::Result::eSuccess && next.result != vk::Result::eSuboptimalKHR)
                return;
            const uint32_t index = next.value;
            const vk::Image image = swapchainImages_[index];
            const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};

            commandBuffer.begin(vk::CommandBufferBeginInfo{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
            commandBuffer.pipelineBarrier(
                vk::PipelineStageFlagBits::eTopOfPipe, vk::PipelineStageFlagBits::eColorAttachmentOutput, {}, {}, {},
                vk::ImageMemoryBarrier{.srcAccessMask = {}, .dstAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                                       .oldLayout = vk::ImageLayout::eUndefined,
                                       .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                                       .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                       .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                       .image = image, .subresourceRange = range});
            vk::RenderingAttachmentInfo attachment;
            attachment.imageView = *imageViews_[index];
            attachment.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
            attachment.loadOp = vk::AttachmentLoadOp::eClear;
            attachment.storeOp = vk::AttachmentStoreOp::eStore;
            attachment.clearValue = vk::ClearValue{.color = {.float32 = linearColor}};
            vk::RenderingInfo rendering;
            rendering.renderArea = vk::Rect2D{{0, 0}, extent_};
            rendering.layerCount = 1;
            rendering.colorAttachmentCount = 1;
            rendering.pColorAttachments = &attachment;
            commandBuffer.beginRendering(rendering);
            commandBuffer.endRendering();
            commandBuffer.pipelineBarrier(
                vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::PipelineStageFlagBits::eBottomOfPipe, {}, {}, {},
                vk::ImageMemoryBarrier{.srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite, .dstAccessMask = {},
                                       .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                                       .newLayout = vk::ImageLayout::ePresentSrcKHR,
                                       .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                       .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                       .image = image, .subresourceRange = range});
            commandBuffer.end();

            constexpr vk::PipelineStageFlags waitStage = vk::PipelineStageFlagBits::eColorAttachmentOutput;
            const vk::CommandBuffer recorded = *commandBuffer;
            const vk::Semaphore waitSemaphore = *acquired;
            const vk::Semaphore signalSemaphore = *rendered;
            vk::raii::Queue queue = device_.getQueue();
            queue.submit(vk::SubmitInfo{.waitSemaphoreCount = 1, .pWaitSemaphores = &waitSemaphore,
                                        .pWaitDstStageMask = &waitStage, .commandBufferCount = 1,
                                        .pCommandBuffers = &recorded, .signalSemaphoreCount = 1,
                                        .pSignalSemaphores = &signalSemaphore});
            const vk::SwapchainKHR swapchain = *swapchain_;
            (void)queue.presentKHR(vk::PresentInfoKHR{.waitSemaphoreCount = 1, .pWaitSemaphores = &signalSemaphore,
                                                      .swapchainCount = 1, .pSwapchains = &swapchain,
                                                      .pImageIndices = &index});
            // The semaphores and pool are one-shot: let the work finish before they go.
            queue.waitIdle();
        } catch (const std::exception &) {
            // Purely cosmetic; the real renderer will present its own frames.
        }
    }

    void Swapchain::recreate() {
        if (!device_.isInitialized())
            return;
        device_.getDevice().waitIdle();
        destroy();
        create();
    }

    void Swapchain::initialize(vk::Format colorFormat) {
        colorFormat_ = colorFormat;
        create();
    }

    void Swapchain::create() {
        const auto surfaceCapabilities = device_.getPhysicalDevice().getSurfaceCapabilitiesKHR(device_.getSurface());
        extent_ = chooseSwapchainExtent(surfaceCapabilities);
        minImageCount_ = chooseSwapMinImageCount(surfaceCapabilities);
        colorFormat_ = chooseSurfaceFormat(
            device_.getPhysicalDevice().getSurfaceFormatsKHR(device_.getSurface()), colorFormat_).format;
        createSwapchain();
        createImageViews();
        LOG_DEBUG("swapchain extent: {}x{}, format: {}", extent_.width, extent_.height, vk::to_string(colorFormat_));
        LOG_INFO("created swapchain with {} images", swapchainImages_.size());
    }

    void Swapchain::destroy() {
        imageViews_.clear();
        swapchainImages_.clear();
        // Assigning a null handle hands the old swapchain over to the
        // temporary, whose destructor then destroys it. release() would only
        // forget the handle and leak the swapchain on every resize.
        swapchain_ = vk::raii::SwapchainKHR{nullptr};
    }

    vk::Extent2D Swapchain::chooseSwapchainExtent(
        vk::SurfaceCapabilitiesKHR const &surfaceCapabilities) const {
        if (surfaceCapabilities.currentExtent.width != std::numeric_limits<uint32_t>::max())
            return surfaceCapabilities.currentExtent;
        const auto [width, height] = device_.getWindow().framebufferSize();
        return {
            .width = std::clamp<uint32_t>(static_cast<uint32_t>(width), surfaceCapabilities.minImageExtent.width,
                                          surfaceCapabilities.maxImageExtent.width),
            .height = std::clamp<uint32_t>(static_cast<uint32_t>(height), surfaceCapabilities.minImageExtent.height,
                                           surfaceCapabilities.maxImageExtent.height)
        };
    }

    uint32_t Swapchain::chooseSwapMinImageCount(vk::SurfaceCapabilitiesKHR const &surfaceCapabilities) {
        uint32_t minImageCount = std::max(3u, surfaceCapabilities.minImageCount);
        if (surfaceCapabilities.maxImageCount > 0 && surfaceCapabilities.maxImageCount < minImageCount)
            minImageCount = surfaceCapabilities.maxImageCount;
        return minImageCount;
    }

    vk::SurfaceFormatKHR Swapchain::chooseSurfaceFormat(
        const std::vector<vk::SurfaceFormatKHR> &availableFormats, vk::Format requiredFormat) {
        auto formatIt = std::ranges::find_if(availableFormats, [requiredFormat](const auto &format) {
            return format.format == requiredFormat &&
                   format.colorSpace == vk::ColorSpaceKHR::eSrgbNonlinear;
        });
        if (formatIt == availableFormats.end())
            formatIt = std::ranges::find_if(availableFormats, [requiredFormat](const auto &format) {
                return format.format == requiredFormat;
            });
        if (formatIt == availableFormats.end())
            throw std::runtime_error(availableFormats.empty()
                                         ? "No surface formats are available for the swapchain"
                                         : "The surface does not support the render pass color format");
        return *formatIt;
    }

    vk::PresentModeKHR Swapchain::choosePresentMode(
        std::vector<vk::PresentModeKHR> const &availablePresentModes) {
        const auto offered = [&](const vk::PresentModeKHR mode) {
            return std::ranges::find(availablePresentModes, mode) != availablePresentModes.end();
        };
        // YORK_UNCAPPED=1 is for measuring frame cost: IMMEDIATE never waits
        // for the display, so the frame rate reports what the frame costs
        // rather than the panel's refresh (it may tear). Otherwise MAILBOX
        // (no tearing, still renders past the refresh) and FIFO as the
        // always-available fallback, which caps at the refresh rate.
        vk::PresentModeKHR chosen = vk::PresentModeKHR::eFifo;
        if (std::getenv("YORK_UNCAPPED") != nullptr && offered(vk::PresentModeKHR::eImmediate))
            chosen = vk::PresentModeKHR::eImmediate;
        else if (offered(vk::PresentModeKHR::eMailbox))
            chosen = vk::PresentModeKHR::eMailbox;
        LOG_INFO("present mode: {}", vk::to_string(chosen));
        return chosen;
    }

    void Swapchain::createSwapchain() {
        const auto surfaceCapabilities = device_.getPhysicalDevice().getSurfaceCapabilitiesKHR(device_.getSurface());
        const auto surfaceFormat = chooseSurfaceFormat(
            device_.getPhysicalDevice().getSurfaceFormatsKHR(device_.getSurface()), colorFormat_);
        const auto presentModes = device_.getPhysicalDevice().getSurfacePresentModesKHR(device_.getSurface());
        // Copyable when the surface allows it, so the screen effects can
        // blur the finished scene; they go without the blur otherwise.
        transferSource_ = static_cast<bool>(surfaceCapabilities.supportedUsageFlags & vk::ImageUsageFlagBits::eTransferSrc);
        vk::SwapchainCreateInfoKHR createInfo{
            .surface = device_.getSurface(),
            .minImageCount = minImageCount_,
            .imageFormat = surfaceFormat.format,
            .imageColorSpace = surfaceFormat.colorSpace,
            .imageExtent = extent_,
            .imageArrayLayers = 1,
            .imageUsage = transferSource_
                ? vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferSrc
                : vk::ImageUsageFlagBits::eColorAttachment,
            .imageSharingMode = vk::SharingMode::eExclusive,
            .preTransform = surfaceCapabilities.currentTransform,
            .compositeAlpha = vk::CompositeAlphaFlagBitsKHR::eOpaque,
            .presentMode = choosePresentMode(presentModes),
            .clipped = true,
            .oldSwapchain = nullptr
        };
        swapchain_ = vk::raii::SwapchainKHR(device_.getDevice(), createInfo);
        swapchainImages_ = swapchain_.getImages();
    }

    void Swapchain::createImageViews() {
        imageViews_.reserve(swapchainImages_.size());
        for (const auto image : swapchainImages_) {
            vk::ImageViewCreateInfo createInfo{
                .image = image,
                .viewType = vk::ImageViewType::e2D,
                .format = colorFormat_,
                .components = {
                    .r = vk::ComponentSwizzle::eIdentity,
                    .g = vk::ComponentSwizzle::eIdentity,
                    .b = vk::ComponentSwizzle::eIdentity,
                    .a = vk::ComponentSwizzle::eIdentity
                },
                .subresourceRange = {
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = 1
                }
            };
            imageViews_.emplace_back(device_.getDevice().createImageView(createInfo));
        }
    }
}
