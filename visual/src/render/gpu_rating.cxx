#include "render/gpu_rating.hxx"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <limits>

#include "render/device.hxx"
#include "render/render_pipeline.hxx"
#include "util/vulkan.hxx"

namespace york::render {
    GpuRating describeGpu(const Device &device) {
        GpuRating rating;
        const vk::PhysicalDeviceProperties properties = device.getPhysicalDevice().getProperties();
        rating.integrated = properties.deviceType != vk::PhysicalDeviceType::eDiscreteGpu;
        constexpr uint32_t kApple = 0x106b;
        rating.tiled = properties.vendorID == kApple;
        rating.device = std::string{properties.deviceName.data()} + " " + std::to_string(properties.driverVersion);
        const vk::PhysicalDeviceMemoryProperties memory = device.getPhysicalDevice().getMemoryProperties();
        for (uint32_t heap = 0; heap < memory.memoryHeapCount; ++heap)
            if (memory.memoryHeaps[heap].flags & vk::MemoryHeapFlagBits::eDeviceLocal)
                rating.memory = std::max<std::uint64_t>(rating.memory, memory.memoryHeaps[heap].size);
        return rating;
    }

    GpuRating rateGpu(const Device &device, const RenderPipeline &pipeline) {
        GpuRating rating = describeGpu(device);
        // A game packed before this shader existed.
        if (!pipeline.hasShader("gpu_rating.frag"))
            return rating;
        const auto &logical = device.getDevice();
        constexpr vk::Extent2D extent{1280, 720};
        constexpr vk::Format format = RenderPipeline::kSceneColorFormat;
        constexpr vk::ImageSubresourceRange whole{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};

        struct Target {
            vk::raii::DeviceMemory memory{nullptr};
            vk::raii::Image image{nullptr};
            vk::raii::ImageView view{nullptr};
        };
        std::array<Target, 2> targets;
        for (Target &target : targets) {
            target.image = logical.createImage(vk::ImageCreateInfo{
                .imageType = vk::ImageType::e2D, .format = format, .extent = {extent.width, extent.height, 1},
                .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
                .tiling = vk::ImageTiling::eOptimal,
                .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled});
            const vk::MemoryRequirements needs = target.image.getMemoryRequirements();
            target.memory = logical.allocateMemory(vk::MemoryAllocateInfo{
                .allocationSize = needs.size,
                .memoryTypeIndex = util::vulkan::findMemoryType(device, needs.memoryTypeBits,
                                                                vk::MemoryPropertyFlagBits::eDeviceLocal)});
            target.image.bindMemory(*target.memory, 0);
            target.view = logical.createImageView(vk::ImageViewCreateInfo{
                .image = *target.image, .viewType = vk::ImageViewType::e2D, .format = format,
                .subresourceRange = whole});
        }

        const vk::raii::Sampler sampler = logical.createSampler(vk::SamplerCreateInfo{
            .magFilter = vk::Filter::eLinear, .minFilter = vk::Filter::eLinear});
        constexpr vk::DescriptorSetLayoutBinding binding{
            .binding = 0, .descriptorType = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eFragment};
        const vk::raii::DescriptorSetLayout setLayout = logical.createDescriptorSetLayout(
            vk::DescriptorSetLayoutCreateInfo{.bindingCount = 1, .pBindings = &binding});
        constexpr vk::DescriptorPoolSize poolSize{vk::DescriptorType::eCombinedImageSampler, 2};
        const vk::raii::DescriptorPool descriptors = logical.createDescriptorPool(vk::DescriptorPoolCreateInfo{
            .flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
            .maxSets = 2, .poolSizeCount = 1, .pPoolSizes = &poolSize});
        const std::array layouts{*setLayout, *setLayout};
        const auto sets = logical.allocateDescriptorSets(vk::DescriptorSetAllocateInfo{
            .descriptorPool = *descriptors, .descriptorSetCount = 2, .pSetLayouts = layouts.data()});
        for (std::size_t i = 0; i < 2; ++i) {
            const vk::DescriptorImageInfo image{*sampler, *targets[i].view, vk::ImageLayout::eShaderReadOnlyOptimal};
            logical.updateDescriptorSets(vk::WriteDescriptorSet{
                .dstSet = *sets[i], .dstBinding = 0, .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &image}, {});
        }

        const vk::raii::PipelineLayout layout = logical.createPipelineLayout(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1, .pSetLayouts = &*setLayout});
        const std::array stages{
            vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eVertex,
                                              .module = pipeline.shaderModule("fullscreen.vert"), .pName = "main"},
            vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eFragment,
                                              .module = pipeline.shaderModule("gpu_rating.frag"), .pName = "main"}};
        const vk::PipelineVertexInputStateCreateInfo vertexInput{};
        constexpr vk::PipelineInputAssemblyStateCreateInfo assembly{.topology = vk::PrimitiveTopology::eTriangleList};
        const vk::Viewport viewport{0.0f, 0.0f, float{extent.width}, float{extent.height}, 0.0f, 1.0f};
        const vk::Rect2D area{{0, 0}, extent};
        const vk::PipelineViewportStateCreateInfo view{
            .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &area};
        constexpr vk::PipelineRasterizationStateCreateInfo raster{
            .polygonMode = vk::PolygonMode::eFill, .cullMode = vk::CullModeFlagBits::eNone, .lineWidth = 1.0f};
        constexpr vk::PipelineMultisampleStateCreateInfo multisample{.rasterizationSamples = vk::SampleCountFlagBits::e1};
        constexpr vk::PipelineColorBlendAttachmentState attachment{
            .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                              vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA};
        const vk::PipelineColorBlendStateCreateInfo blend{.attachmentCount = 1, .pAttachments = &attachment};
        const vk::PipelineRenderingCreateInfo rendering{.colorAttachmentCount = 1, .pColorAttachmentFormats = &format};
        const vk::raii::Pipeline program = logical.createGraphicsPipeline(nullptr, vk::GraphicsPipelineCreateInfo{
            .pNext = &rendering, .stageCount = static_cast<uint32_t>(stages.size()), .pStages = stages.data(),
            .pVertexInputState = &vertexInput, .pInputAssemblyState = &assembly, .pViewportState = &view,
            .pRasterizationState = &raster, .pMultisampleState = &multisample, .pColorBlendState = &blend,
            .layout = *layout});

        const vk::raii::CommandPool commands = logical.createCommandPool(vk::CommandPoolCreateInfo{
            .flags = vk::CommandPoolCreateFlagBits::eTransient, .queueFamilyIndex = device.findGraphicsQueueFamilyIndex()});
        const vk::raii::Fence fence = logical.createFence({});
        const auto run = [&](const int passes) {
            auto buffers = logical.allocateCommandBuffers(vk::CommandBufferAllocateInfo{
                .commandPool = *commands, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1});
            const vk::raii::CommandBuffer &record = buffers.front();
            record.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
            const auto turn = [&](const Target &target, const vk::ImageLayout from, const vk::ImageLayout to) {
                const vk::ImageMemoryBarrier change{
                    .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                    .dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eColorAttachmentWrite,
                    .oldLayout = from, .newLayout = to,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = *target.image, .subresourceRange = whole};
                constexpr auto both = vk::PipelineStageFlagBits::eColorAttachmentOutput |
                                      vk::PipelineStageFlagBits::eFragmentShader;
                record.pipelineBarrier(both, both, {}, {}, {}, change);
            };
            turn(targets[1], vk::ImageLayout::eUndefined, vk::ImageLayout::eShaderReadOnlyOptimal);
            record.bindPipeline(vk::PipelineBindPoint::eGraphics, *program);
            for (int pass = 0; pass < passes; ++pass) {
                const Target &target = targets[pass % 2];
                turn(target, vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal);
                const vk::RenderingAttachmentInfo color{
                    .imageView = *target.view, .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
                    .loadOp = vk::AttachmentLoadOp::eDontCare, .storeOp = vk::AttachmentStoreOp::eStore};
                record.beginRendering(vk::RenderingInfo{
                    .renderArea = area, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &color});
                record.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *layout, 0, *sets[(pass + 1) % 2], {});
                record.draw(3, 1, 0, 0);
                record.endRendering();
                turn(target, vk::ImageLayout::eColorAttachmentOptimal, vk::ImageLayout::eShaderReadOnlyOptimal);
            }
            record.end();
            const auto begin = std::chrono::steady_clock::now();
            device.getQueue().submit(vk::SubmitInfo{.commandBufferCount = 1, .pCommandBuffers = &*record}, *fence);
            if (logical.waitForFences(*fence, true, 2'000'000'000ull) != vk::Result::eSuccess) {
                logical.waitIdle();
                logical.resetFences(*fence);
                return std::numeric_limits<double>::infinity();
            }
            logical.resetFences(*fence);
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
        };

        // An idle GPU starts out slow, a laptop's by five times and for half a
        // second or more: keep it busy until it has run no faster for a while.
        // The short run's time is taken off the long one's,
        // which leaves out what every submission costs.
        const auto begin = std::chrono::steady_clock::now();
        const auto spent = [&] {
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
        };
        const double least = rating.integrated ? 60.0 : 700.0, most = rating.integrated ? 150.0 : 1500.0;
        const double settled = rating.integrated ? 0.0 : 300.0;
        double best = std::numeric_limits<double>::infinity();
        double improvedAt = 0.0;
        for (int round = 0; (round < 3 || spent() < least || spent() - improvedAt < settled) && spent() < most; ++round) {
            const double shorter = run(2);
            const double longer = run(10);
            if (longer <= shorter)
                continue;
            const double pass = (longer - shorter) / 8.0;
            if (pass < best * 0.95)
                improvedAt = spent();
            best = std::min(best, pass);
        }
        rating.passMs = std::isfinite(best) ? best : 0.0;
        return rating;
    }
}
