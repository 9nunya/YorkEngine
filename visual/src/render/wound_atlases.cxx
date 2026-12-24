#include "render/wound_atlases.hxx"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>

#include "render/shader.hxx"
#include "types/vertex.hxx"
#include "util/fs.hxx"
#include "util/vulkan.hxx"

namespace york::render {
    namespace {
        // stain/wound.frag's Mark (std430).
        struct alignas(16) GpuMark {
            glm::vec4 centre, across, down, cell, look;
        };
        static_assert(sizeof(GpuMark) == 80);

        // stain/wound.vert's and wound.frag's push constants.
        struct Push {
            glm::vec4 scale;
            glm::vec2 offset;
            uint32_t first;
            uint32_t count;
        };
        static_assert(sizeof(Push) == 32);

        constexpr vk::Format kFormat = vk::Format::eR8G8B8A8Srgb;
        constexpr vk::ShaderStageFlags kPushStages = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment;

        constexpr std::array<vk::DescriptorSetLayoutBinding, 2> kSampleBindings{{
            {.binding = 0, .descriptorType = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 1, .descriptorType = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
        }};

        vk::ImageSubresourceRange levels(const uint32_t first, const uint32_t count) {
            return {vk::ImageAspectFlagBits::eColor, first, count, 0, 1};
        }
    }

    std::span<const vk::DescriptorSetLayoutBinding> WoundAtlases::sampleBindings() { return kSampleBindings; }

    WoundAtlases::WoundAtlases(Device &device, const ShaderSource &shaders) : device_{device} {
        const vk::raii::Device &vkDevice = device_.getDevice();
        const vk::Device handle = *vkDevice;
        const auto &d = dispatcher();
        sampler_ = vkDevice.createSampler(vk::SamplerCreateInfo{
            .magFilter = vk::Filter::eLinear, .minFilter = vk::Filter::eLinear, .mipmapMode = vk::SamplerMipmapMode::eLinear,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge, .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge, .maxLod = VK_LOD_CLAMP_NONE,
        });
        sampleLayout_ = vkDevice.createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo{
            .bindingCount = static_cast<uint32_t>(kSampleBindings.size()), .pBindings = kSampleBindings.data()});
        std::array<vk::DescriptorSetLayoutBinding, 3> inputs{};
        for (uint32_t i = 0; i < inputs.size(); ++i)
            inputs[i] = {.binding = i,
                         .descriptorType = i == 0 ? vk::DescriptorType::eStorageBuffer : vk::DescriptorType::eCombinedImageSampler,
                         .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment};
        inputLayout_ = vkDevice.createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo{
            .bindingCount = static_cast<uint32_t>(inputs.size()), .pBindings = inputs.data()});
        const vk::DescriptorSetLayout inputLayout = *inputLayout_;
        const vk::PushConstantRange range{.stageFlags = kPushStages, .offset = 0, .size = sizeof(Push)};
        layout_ = vkDevice.createPipelineLayout(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1, .pSetLayouts = &inputLayout, .pushConstantRangeCount = 1, .pPushConstantRanges = &range});

        // The renderer's shader modules, or compiled here from the source tree.
        std::vector<vk::raii::ShaderModule> compiled;
        const auto module = [&](const std::string_view name, const ShaderStage stage) -> vk::ShaderModule {
            if (shaders)
                return shaders(name);
#if defined(YORK_SOURCE_ROOT)
            const std::filesystem::path root = std::filesystem::path{YORK_SOURCE_ROOT} / "shaders";
#else
            const std::filesystem::path root = std::filesystem::current_path() / "shaders";
#endif
            const std::string source = expandIncludes(util::fs::read_file_string(root / std::string{name}), root);
            const std::vector<uint32_t> words = ShaderCompiler{}.compile(source, stage, name);
            if (words.empty())
                throw std::runtime_error("could not compile " + std::string{name});
            compiled.push_back(vkDevice.createShaderModule(vk::ShaderModuleCreateInfo{
                .codeSize = words.size() * sizeof(uint32_t), .pCode = words.data()}));
            return *compiled.back();
        };
        const std::array stages{
            vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eVertex,
                                              .module = module("stain/wound.vert", ShaderStage::Vertex), .pName = "main"},
            vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eFragment,
                                              .module = module("stain/wound.frag", ShaderStage::Fragment), .pName = "main"},
        };
        const vk::VertexInputBindingDescription binding{
            .binding = 0, .stride = sizeof(types::Vertex), .inputRate = vk::VertexInputRate::eVertex};
        const std::array attributes{
            vk::VertexInputAttributeDescription{.location = 0, .binding = 0, .format = vk::Format::eR32G32B32Sfloat,
                                                .offset = offsetof(types::Vertex, position)},
            vk::VertexInputAttributeDescription{.location = 1, .binding = 0, .format = vk::Format::eR32G32Sfloat,
                                                .offset = offsetof(types::Vertex, uv)},
            vk::VertexInputAttributeDescription{.location = 2, .binding = 0, .format = vk::Format::eR32G32B32Sfloat,
                                                .offset = offsetof(types::Vertex, normal)},
        };
        const vk::PipelineVertexInputStateCreateInfo vertexInput{
            .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &binding,
            .vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size()),
            .pVertexAttributeDescriptions = attributes.data()};
        const vk::PipelineInputAssemblyStateCreateInfo assembly{.topology = vk::PrimitiveTopology::eTriangleList};
        const vk::PipelineViewportStateCreateInfo viewport{.viewportCount = 1, .scissorCount = 1};
        const vk::PipelineRasterizationStateCreateInfo rasterization{
            .polygonMode = vk::PolygonMode::eFill, .cullMode = vk::CullModeFlagBits::eNone,
            .frontFace = vk::FrontFace::eCounterClockwise, .lineWidth = 1.0f};
        const vk::PipelineMultisampleStateCreateInfo multisample{.rasterizationSamples = vk::SampleCountFlagBits::e1};
        const vk::PipelineDepthStencilStateCreateInfo depth{};
        constexpr vk::ColorComponentFlags rgba = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                                                 vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
        const std::array blends{vk::PipelineColorBlendAttachmentState{.blendEnable = false, .colorWriteMask = rgba},
                                vk::PipelineColorBlendAttachmentState{.blendEnable = false, .colorWriteMask = rgba}};
        const vk::PipelineColorBlendStateCreateInfo blend{.attachmentCount = 2, .pAttachments = blends.data()};
        constexpr std::array dynamics{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
        const vk::PipelineDynamicStateCreateInfo dynamic{.dynamicStateCount = 2, .pDynamicStates = dynamics.data()};
        constexpr std::array formats{kFormat, kFormat};
        const vk::PipelineRenderingCreateInfo rendering{.colorAttachmentCount = 2, .pColorAttachmentFormats = formats.data()};
        pipeline_ = vkDevice.createGraphicsPipeline(nullptr, vk::GraphicsPipelineCreateInfo{
            .pNext = &rendering, .stageCount = static_cast<uint32_t>(stages.size()), .pStages = stages.data(),
            .pVertexInputState = &vertexInput, .pInputAssemblyState = &assembly, .pViewportState = &viewport,
            .pRasterizationState = &rasterization, .pMultisampleState = &multisample, .pDepthStencilState = &depth,
            .pColorBlendState = &blend, .pDynamicState = &dynamic, .layout = *layout_});

        const vk::DescriptorPoolSize size{.type = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = 2};
        defaultPool_ = vkDevice.createDescriptorPool(vk::DescriptorPoolCreateInfo{
            .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &size});
        for (Image &image : defaults_)
            image = makeImage(1, 1);
        const vk::DescriptorSetLayout sampleLayout = *sampleLayout_;
        const vk::DescriptorSetAllocateInfo allocate{.descriptorPool = *defaultPool_, .descriptorSetCount = 1,
                                                     .pSetLayouts = &sampleLayout};
        if (handle.allocateDescriptorSets(&allocate, &defaultSet_, d) != vk::Result::eSuccess)
            throw std::runtime_error("could not allocate the default wound set");
        writeSampleSet(defaultSet_, defaults_);
    }

    WoundAtlases::~WoundAtlases() = default;

    WoundAtlases::Image WoundAtlases::makeImage(const uint32_t size, const uint32_t levelCount) const {
        using U = vk::ImageUsageFlagBits;
        const vk::raii::Device &vkDevice = device_.getDevice();
        Image image;
        image.image = vkDevice.createImage(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D, .format = kFormat, .extent = {size, size, 1}, .mipLevels = levelCount,
            .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1, .tiling = vk::ImageTiling::eOptimal,
            .usage = U::eColorAttachment | U::eSampled | U::eTransferSrc | U::eTransferDst,
            .sharingMode = vk::SharingMode::eExclusive, .initialLayout = vk::ImageLayout::eUndefined});
        const vk::MemoryRequirements needs = image.image.getMemoryRequirements();
        image.memory = vkDevice.allocateMemory(vk::MemoryAllocateInfo{
            .allocationSize = needs.size,
            .memoryTypeIndex = util::vulkan::findMemoryType(device_, needs.memoryTypeBits,
                                                            vk::MemoryPropertyFlagBits::eDeviceLocal)});
        image.image.bindMemory(*image.memory, 0);
        const auto view = [&](const uint32_t count) {
            return vkDevice.createImageView(vk::ImageViewCreateInfo{
                .image = *image.image, .viewType = vk::ImageViewType::e2D, .format = kFormat,
                .subresourceRange = levels(0, count)});
        };
        image.view = view(levelCount);
        image.target = view(1);
        return image;
    }

    void WoundAtlases::writeSampleSet(const vk::DescriptorSet set, const std::array<Image, 2> &maps) const {
        std::array<vk::DescriptorImageInfo, 2> infos{};
        std::array<vk::WriteDescriptorSet, 2> writes{};
        for (uint32_t i = 0; i < 2; ++i) {
            infos[i] = {.sampler = *sampler_, .imageView = *maps[i].view, .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal};
            writes[i] = {.dstSet = set, .dstBinding = i, .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &infos[i]};
        }
        const vk::Device handle = *device_.getDevice();
        handle.updateDescriptorSets(2, writes.data(), 0, nullptr, dispatcher());
    }

    std::unique_ptr<WoundAtlases::Atlas> WoundAtlases::makeAtlas(const uint32_t resolution) const {
        const vk::raii::Device &vkDevice = device_.getDevice();
        auto atlas = std::make_unique<Atlas>();
        atlas->resolution = resolution;
        atlas->levels = std::max(1, std::bit_width(resolution) - 3); // down to 8 texels or so
        for (Image &image : atlas->maps)
            image = makeImage(resolution, atlas->levels);
        const vk::DescriptorPoolSize size{.type = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = 2};
        atlas->pool = vkDevice.createDescriptorPool(vk::DescriptorPoolCreateInfo{
            .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &size});
        const vk::DescriptorSetLayout layout = *sampleLayout_;
        const vk::DescriptorSetAllocateInfo allocate{.descriptorPool = *atlas->pool, .descriptorSetCount = 1, .pSetLayouts = &layout};
        const vk::Device handle = *vkDevice;
        if (handle.allocateDescriptorSets(&allocate, &atlas->set, dispatcher()) != vk::Result::eSuccess)
            throw std::runtime_error("could not allocate a wound atlas set");
        writeSampleSet(atlas->set, atlas->maps);
        return atlas;
    }

    // The sheet's textures and, per frame slot, the set that paints from it.
    // The mark and index buffers come with the first sheet: a game without
    // wounds never pays for them.
    const WoundAtlases::Sheet &WoundAtlases::sheet(const std::shared_ptr<const WoundSheet> &source) {
        if (const auto found = sheets_.find(source.get()); found != sheets_.end())
            return *found->second;
        const vk::raii::Device &vkDevice = device_.getDevice();
        if (!slots_.front().mappedMarks) {
            constexpr auto host = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
            for (Slot &slot : slots_) {
                constexpr vk::DeviceSize markBytes = sizeof(GpuMark) * kMaxMarksPerFrame;
                constexpr vk::DeviceSize indexBytes = sizeof(uint32_t) * kMaxIndicesPerFrame;
                auto marks = util::vulkan::createBuffer(device_, markBytes, vk::BufferUsageFlagBits::eStorageBuffer, host);
                auto indices = util::vulkan::createBuffer(device_, indexBytes, vk::BufferUsageFlagBits::eIndexBuffer, host);
                slot.marks = std::move(marks.buffer);
                slot.markMemory = std::move(marks.memory);
                slot.indices = std::move(indices.buffer);
                slot.indexMemory = std::move(indices.memory);
                slot.mappedMarks = slot.markMemory.mapMemory(0, markBytes);
                slot.mappedIndices = slot.indexMemory.mapMemory(0, indexBytes);
            }
        }
        auto made = std::make_unique<Sheet>();
        made->source = source;
        made->filter = std::make_unique<TextureImage>(device_, source->filter);
        made->flesh = std::make_unique<TextureImage>(device_, source->flesh);
        const std::array sizes{
            vk::DescriptorPoolSize{.type = vk::DescriptorType::eStorageBuffer, .descriptorCount = kSlots},
            vk::DescriptorPoolSize{.type = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = 2 * kSlots}};
        made->pool = vkDevice.createDescriptorPool(vk::DescriptorPoolCreateInfo{
            .maxSets = kSlots, .poolSizeCount = static_cast<uint32_t>(sizes.size()), .pPoolSizes = sizes.data()});
        std::array<vk::DescriptorSetLayout, kSlots> layouts;
        layouts.fill(*inputLayout_);
        const vk::DescriptorSetAllocateInfo allocate{.descriptorPool = *made->pool, .descriptorSetCount = kSlots,
                                                     .pSetLayouts = layouts.data()};
        const vk::Device handle = *vkDevice;
        if (handle.allocateDescriptorSets(&allocate, made->sets.data(), dispatcher()) != vk::Result::eSuccess)
            throw std::runtime_error("could not allocate wound sheet sets");
        for (uint32_t k = 0; k < kSlots; ++k) {
            const vk::DescriptorBufferInfo buffer{.buffer = *slots_[k].marks, .offset = 0, .range = vk::WholeSize};
            const std::array images{
                vk::DescriptorImageInfo{.sampler = *sampler_, .imageView = made->filter->view(),
                                        .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
                vk::DescriptorImageInfo{.sampler = *sampler_, .imageView = made->flesh->view(),
                                        .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal}};
            const std::array writes{
                vk::WriteDescriptorSet{.dstSet = made->sets[k], .dstBinding = 0, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &buffer},
                vk::WriteDescriptorSet{.dstSet = made->sets[k], .dstBinding = 1, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &images[0]},
                vk::WriteDescriptorSet{.dstSet = made->sets[k], .dstBinding = 2, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &images[1]}};
            handle.updateDescriptorSets(static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr, dispatcher());
        }
        return *sheets_.emplace(source.get(), std::move(made)).first->second;
    }

    void WoundAtlases::paint(const vk::CommandBuffer commands, Atlas &atlas, const Draw &draw, const vk::DescriptorSet inputs,
                             const vk::Buffer indices, const uint32_t firstMark, const uint32_t markCount,
                             const uint32_t firstIndex, const uint32_t indexCount) const {
        const auto &d = dispatcher();
        const auto barrier = [&](const uint32_t first, const uint32_t count, const vk::ImageLayout from, const vk::ImageLayout to,
                                 const vk::PipelineStageFlags fromStage, const vk::AccessFlags fromAccess,
                                 const vk::PipelineStageFlags toStage, const vk::AccessFlags toAccess) {
            std::array<vk::ImageMemoryBarrier, 2> barriers{};
            for (std::size_t i = 0; i < 2; ++i)
                barriers[i] = {.srcAccessMask = fromAccess, .dstAccessMask = toAccess, .oldLayout = from, .newLayout = to,
                               .srcQueueFamilyIndex = vk::QueueFamilyIgnored, .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
                               .image = *atlas.maps[i].image, .subresourceRange = levels(first, count)};
            commands.pipelineBarrier(fromStage, toStage, {}, 0, nullptr, 0, nullptr, 2, barriers.data(), d);
        };
        using L = vk::ImageLayout;
        using S = vk::PipelineStageFlagBits;
        using A = vk::AccessFlagBits;
        // Repainted whole: what was there can go, once the last frame has read it.
        barrier(0, 1, L::eUndefined, L::eColorAttachmentOptimal, S::eFragmentShader, {}, S::eColorAttachmentOutput, A::eColorAttachmentWrite);
        std::array<vk::RenderingAttachmentInfo, 2> attachments{};
        for (std::size_t i = 0; i < 2; ++i)
            attachments[i] = {.imageView = *atlas.maps[i].target, .imageLayout = L::eColorAttachmentOptimal,
                              .loadOp = vk::AttachmentLoadOp::eClear, .storeOp = vk::AttachmentStoreOp::eStore,
                              .clearValue = vk::ClearValue{.color = {.float32 = i == 0
                                  ? std::array<float, 4>{1.0f, 1.0f, 1.0f, 0.5f} : std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}}}};
        const vk::Rect2D area{{0, 0}, {atlas.resolution, atlas.resolution}};
        const vk::RenderingInfo rendering{.renderArea = area, .layerCount = 1, .colorAttachmentCount = 2,
                                          .pColorAttachments = attachments.data()};
        commands.beginRendering(&rendering, d);
        if (indexCount > 0) {
            const float edge = static_cast<float>(atlas.resolution);
            const vk::Viewport viewport{0.0f, 0.0f, edge, edge, 0.0f, 1.0f};
            commands.setViewport(0, 1, &viewport, d);
            commands.setScissor(0, 1, &area, d);
            commands.bindPipeline(vk::PipelineBindPoint::eGraphics, *pipeline_, d);
            commands.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *layout_, 0, 1, &inputs, 0, nullptr, d);
            constexpr vk::DeviceSize zero = 0;
            commands.bindVertexBuffers(0, 1, &draw.vertexBuffer, &zero, d);
            commands.bindIndexBuffer(indices, 0, vk::IndexType::eUint32, d);
            const float texel = 2.0f / edge;
            constexpr std::array<glm::vec2, 9> kShifts{{{-1.5f, -1.5f}, {1.5f, -1.5f}, {-1.5f, 1.5f}, {1.5f, 1.5f},
                                                        {-1.5f, 0.0f}, {1.5f, 0.0f}, {0.0f, -1.5f}, {0.0f, 1.5f}, {0.0f, 0.0f}}};
            for (const glm::vec2 shift : kShifts) {
                const Push push{.scale = glm::vec4{draw.scale, 0.0f}, .offset = shift * texel, .first = firstMark, .count = markCount};
                commands.pushConstants(*layout_, kPushStages, 0, sizeof(push), &push, d);
                commands.drawIndexed(indexCount, 1, firstIndex, 0, 0, d);
            }
        }
        commands.endRendering(d);
        barrier(0, 1, L::eColorAttachmentOptimal, L::eTransferSrcOptimal, S::eColorAttachmentOutput, A::eColorAttachmentWrite,
                S::eTransfer, A::eTransferRead);
        if (atlas.levels > 1)
            barrier(1, atlas.levels - 1, L::eUndefined, L::eTransferDstOptimal, S::eFragmentShader, {}, S::eTransfer, A::eTransferWrite);
        for (uint32_t level = 1; level < atlas.levels; ++level) {
            const auto extent = [&](const uint32_t l) { return static_cast<int32_t>(std::max(1u, atlas.resolution >> l)); };
            const vk::ImageBlit blit{
                .srcSubresource = {vk::ImageAspectFlagBits::eColor, level - 1, 0, 1},
                .srcOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{extent(level - 1), extent(level - 1), 1}},
                .dstSubresource = {vk::ImageAspectFlagBits::eColor, level, 0, 1},
                .dstOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{extent(level), extent(level), 1}}};
            for (const Image &map : atlas.maps)
                commands.blitImage(*map.image, L::eTransferSrcOptimal, *map.image, L::eTransferDstOptimal, 1, &blit,
                                   vk::Filter::eLinear, d);
            barrier(level, 1, L::eTransferDstOptimal, L::eTransferSrcOptimal, S::eTransfer, A::eTransferWrite, S::eTransfer, A::eTransferRead);
        }
        barrier(0, atlas.levels, L::eTransferSrcOptimal, L::eShaderReadOnlyOptimal, S::eTransfer, A::eTransferRead,
                S::eFragmentShader, A::eShaderRead);
    }

    void WoundAtlases::record(const vk::CommandBuffer commands, const uint32_t slotIndex, const std::span<const Draw> draws,
                              const double now) {
        const auto &d = dispatcher();
        ++recordCount_;
        // Retired kSlots records ago: no frame in flight can still read them.
        std::erase_if(retired_, [&](const Retired &old) { return old.until <= recordCount_; });
        if (!defaultsCleared_) {
            for (std::size_t i = 0; i < 2; ++i) {
                vk::ImageMemoryBarrier barrier{
                    .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
                    .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eTransferDstOptimal,
                    .srcQueueFamilyIndex = vk::QueueFamilyIgnored, .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
                    .image = *defaults_[i].image, .subresourceRange = levels(0, 1)};
                commands.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe, vk::PipelineStageFlagBits::eTransfer, {}, 0, nullptr,
                                         0, nullptr, 1, &barrier, d);
                const float v = i == 0 ? 1.0f : 0.0f;
                const vk::ClearColorValue value{std::array<float, 4>{v, v, v, v * 0.5f}};
                const vk::ImageSubresourceRange range = levels(0, 1);
                commands.clearColorImage(*defaults_[i].image, vk::ImageLayout::eTransferDstOptimal, &value, 1, &range, d);
                barrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
                barrier.dstAccessMask = vk::AccessFlagBits::eShaderRead;
                barrier.oldLayout = vk::ImageLayout::eTransferDstOptimal;
                barrier.newLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
                commands.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eFragmentShader, {}, 0,
                                         nullptr, 0, nullptr, 1, &barrier, d);
            }
            defaultsCleared_ = true;
        }
        const auto retire = [&](auto it) {
            retired_.push_back({.atlas = std::move(it->second), .until = recordCount_ + kSlots});
            return atlases_.erase(it);
        };

        const uint32_t slot = slotIndex % kSlots;
        uint32_t marksUsed = 0, indicesUsed = 0;
        for (const Draw &draw : draws) {
            if (!draw.layer || !draw.layer->sheet)
                continue;
            const Sheet &images = sheet(draw.layer->sheet);
            for (uint32_t primitive = 0; primitive < draw.layer->surfaces.size(); ++primitive) {
                const WoundLayer::Surface &surface = draw.layer->surfaces[primitive];
                const auto key = std::pair{draw.layer->surface, primitive};
                auto found = atlases_.find(key);
                if (surface.marks.empty() || surface.indices.empty()) {
                    // Healed (or never hurt): it is read as unhurt from here on.
                    if (found != atlases_.end()) retire(found);
                    continue;
                }
                if (found != atlases_.end() && found->second->resolution != surface.resolution) {
                    retire(found);
                    found = atlases_.end();
                }
                if (found != atlases_.end()) {
                    found->second->lastSeen = now;
                    if (found->second->revision == draw.layer->revision) continue;
                }
                const auto marks = static_cast<uint32_t>(std::min<std::size_t>(surface.marks.size(), kMaxMarksPerFrame));
                const auto count = static_cast<uint32_t>(std::min<std::size_t>(surface.indices.size(), kMaxIndicesPerFrame));
                if (marks > kMaxMarksPerFrame - marksUsed || count > kMaxIndicesPerFrame - indicesUsed)
                    continue; // next frame
                if (found == atlases_.end())
                    found = atlases_.emplace(key, makeAtlas(surface.resolution)).first;
                Atlas &atlas = *found->second;
                atlas.lastSeen = now;
                auto *gpu = static_cast<GpuMark *>(slots_[slot].mappedMarks) + marksUsed;
                for (uint32_t i = 0; i < marks; ++i) {
                    const WoundMark &m = surface.marks[i];
                    gpu[i] = {.centre = {m.centre, m.halfSize.x}, .across = {m.across, m.halfSize.y}, .down = {m.down, m.depth},
                              .cell = m.cell, .look = {m.amount, m.wetness, m.relief, 0.0f}};
                }
                std::memcpy(static_cast<uint32_t *>(slots_[slot].mappedIndices) + indicesUsed, surface.indices.data(),
                            count * sizeof(uint32_t));
                paint(commands, atlas, draw, images.sets[slot], *slots_[slot].indices, marksUsed, marks, indicesUsed, count);
                atlas.revision = draw.layer->revision;
                marksUsed += marks;
                indicesUsed += count;
            }
        }
        for (auto it = atlases_.begin(); it != atlases_.end();)
            it = now - it->second->lastSeen > kEvictSeconds ? retire(it) : std::next(it);
    }

    vk::DescriptorSet WoundAtlases::sampleSet(const uint64_t surface, const uint32_t primitive) const {
        const auto found = atlases_.find({surface, primitive});
        return found == atlases_.end() ? defaultSet_ : found->second->set;
    }

    std::pair<vk::Image, vk::Image> WoundAtlases::images(const uint64_t surface, const uint32_t primitive) const {
        const auto found = atlases_.find({surface, primitive});
        if (found == atlases_.end())
            return {};
        return {*found->second->maps[0].image, *found->second->maps[1].image};
    }
}
