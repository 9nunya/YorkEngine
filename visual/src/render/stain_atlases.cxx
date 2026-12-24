#include "render/stain_atlases.hxx"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>

#include "render/shader.hxx"
#include "types/vertex.hxx"
#include "util/fs.hxx"
#include "util/vulkan.hxx"

namespace york::render {
    namespace {
        // stain/splat.frag's Impact (std430).
        struct alignas(16) GpuImpact {
            glm::vec4 pointRadius;
            glm::vec4 colorAmount;
            glm::vec4 wetSeed;
            glm::vec4 dryParams; // x residue, y clot, z dry rate (per second, as a share of 0.1)
        };
        static_assert(sizeof(GpuImpact) == 64);

        // stain/uv.vert's and splat.frag's push constants.
        struct SplatPush {
            glm::vec4 scale;
            glm::uvec4 range;
        };
        static_assert(sizeof(SplatPush) == 32);

        // stain/update.glsl's push constants.
        struct UpdatePush {
            float dt;
            float absorbency;
            float dryRate; // scale on each texel's own rate: 1 on bare skin, less on cloth
            int32_t size;
        };
        static_assert(sizeof(UpdatePush) == 16);

        constexpr vk::Format kColorFormat = vk::Format::eR8G8B8A8Unorm;
        constexpr vk::Format kMaskFormat = vk::Format::eR8Unorm;
        // The dry rate (wetness per second) a texel's rate channel of 1 means.
        constexpr float kDryRateScale = 0.1f;
        constexpr vk::ImageSubresourceRange kColorRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
        constexpr vk::PipelineStageFlags kSampledStages =
            vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader;

        constexpr std::array<vk::DescriptorSetLayoutBinding, 2> kSampleBindings{{
            {.binding = 0, .descriptorType = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 1, .descriptorType = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
        }};

        // A stagger in [0, 1) per surface, so atlases do not all update on
        // the same frame.
        double stagger(const uint64_t surface) {
            const double golden = static_cast<double>(surface) * 0.6180339887498949;
            return golden - std::floor(golden);
        }

        bool supports(const Device &device, const vk::Format format, const vk::FormatFeatureFlags features) {
            const vk::FormatProperties properties = device.getPhysicalDevice().getFormatProperties(format);
            return (properties.optimalTilingFeatures & features) == features;
        }
    }

    std::span<const vk::DescriptorSetLayoutBinding> StainAtlases::sampleBindings() {
        return kSampleBindings;
    }

    StainAtlases::StainAtlases(Device &device, const ShaderSource &shaders) : device_{device} {
        const vk::raii::Device &vkDevice = device_.getDevice();
        using F = vk::FormatFeatureFlagBits;
        const vk::FormatFeatureFlags atlasFeatures = F::eSampledImage | F::eStorageImage | F::eColorAttachment |
                                                     F::eColorAttachmentBlend | F::eTransferDst | F::eTransferSrc;
        if (!supports(device_, kColorFormat, atlasFeatures))
            throw std::runtime_error("RGBA8 cannot be a stain atlas on this device");
        // The wetness image holds four channels (stain.glsl): wetness, the
        // share of coverage left when dry, how far it clots, and how fast it
        // dries. RGBA8 is what stores them everywhere.
        wetFormat_ = kColorFormat;

        const auto sampler = [&](const vk::Filter filter) {
            return vkDevice.createSampler(vk::SamplerCreateInfo{
                .magFilter = filter, .minFilter = filter, .mipmapMode = vk::SamplerMipmapMode::eNearest,
                .addressModeU = vk::SamplerAddressMode::eClampToEdge,
                .addressModeV = vk::SamplerAddressMode::eClampToEdge,
                .addressModeW = vk::SamplerAddressMode::eClampToEdge, .maxLod = 0.0f,
            });
        };
        linearSampler_ = sampler(vk::Filter::eLinear);
        nearestSampler_ = sampler(vk::Filter::eNearest);

        sampleLayout_ = vkDevice.createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo{
            .bindingCount = static_cast<uint32_t>(kSampleBindings.size()), .pBindings = kSampleBindings.data(),
        });
        const vk::DescriptorSetLayoutBinding impactBinding{
            .binding = 0, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eFragment,
        };
        impactLayout_ = vkDevice.createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo{
            .bindingCount = 1, .pBindings = &impactBinding,
        });
        std::array<vk::DescriptorSetLayoutBinding, 5> updateBindings{};
        for (uint32_t i = 0; i < updateBindings.size(); ++i)
            updateBindings[i] = vk::DescriptorSetLayoutBinding{
                .binding = i,
                .descriptorType = i < 3 ? vk::DescriptorType::eCombinedImageSampler : vk::DescriptorType::eStorageImage,
                .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute,
            };
        updateSetLayout_ = vkDevice.createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo{
            .bindingCount = static_cast<uint32_t>(updateBindings.size()), .pBindings = updateBindings.data(),
        });

        const vk::DescriptorSetLayout impactSetLayout = *impactLayout_;
        const vk::PushConstantRange splatPush{
            .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
            .offset = 0, .size = sizeof(SplatPush),
        };
        drawLayout_ = vkDevice.createPipelineLayout(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1, .pSetLayouts = &impactSetLayout, .pushConstantRangeCount = 1, .pPushConstantRanges = &splatPush,
        });
        const vk::DescriptorSetLayout updateSetLayout = *updateSetLayout_;
        const vk::PushConstantRange updatePush{
            .stageFlags = vk::ShaderStageFlagBits::eCompute, .offset = 0, .size = sizeof(UpdatePush),
        };
        updatePipelineLayout_ = vkDevice.createPipelineLayout(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1, .pSetLayouts = &updateSetLayout, .pushConstantRangeCount = 1, .pPushConstantRanges = &updatePush,
        });

        // Shader modules: the renderer's, or compiled here from the source
        // tree (kept alive until the pipelines exist).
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
            const ShaderCompiler compiler;
            const std::vector<uint32_t> words = compiler.compile(source, stage, name);
            if (words.empty())
                throw std::runtime_error("could not compile " + std::string{name});
            compiled.push_back(vkDevice.createShaderModule(vk::ShaderModuleCreateInfo{
                .codeSize = words.size() * sizeof(uint32_t), .pCode = words.data(),
            }));
            return *compiled.back();
        };
        const vk::ShaderModule uvVertex = module("stain/uv.vert", ShaderStage::Vertex);
        const vk::ShaderModule maskFragment = module("stain/mask.frag", ShaderStage::Fragment);
        const vk::ShaderModule splatFragment = module("stain/splat.frag", ShaderStage::Fragment);
        const vk::ShaderModule updateCompute = module(
            wetFormat_ == vk::Format::eR8Unorm ? "stain/update.comp" : "stain/update_rgba8.comp", ShaderStage::Compute);

        // Both graphics passes draw the mesh in uv0 space: every triangle,
        // either winding, no depth.
        const auto graphics = [&](const vk::ShaderModule fragment, const std::span<const vk::Format> formats,
                                  const std::span<const vk::PipelineColorBlendAttachmentState> blends) {
            const std::array stages{
                vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eVertex, .module = uvVertex, .pName = "main"},
                vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eFragment, .module = fragment, .pName = "main"},
            };
            const vk::VertexInputBindingDescription binding{
                .binding = 0, .stride = sizeof(types::Vertex), .inputRate = vk::VertexInputRate::eVertex,
            };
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
                .pVertexAttributeDescriptions = attributes.data(),
            };
            const vk::PipelineInputAssemblyStateCreateInfo inputAssembly{.topology = vk::PrimitiveTopology::eTriangleList};
            const vk::PipelineViewportStateCreateInfo viewport{.viewportCount = 1, .scissorCount = 1};
            const vk::PipelineRasterizationStateCreateInfo rasterization{
                .polygonMode = vk::PolygonMode::eFill, .cullMode = vk::CullModeFlagBits::eNone,
                .frontFace = vk::FrontFace::eCounterClockwise, .lineWidth = 1.0f,
            };
            const vk::PipelineMultisampleStateCreateInfo multisample{.rasterizationSamples = vk::SampleCountFlagBits::e1};
            const vk::PipelineDepthStencilStateCreateInfo depth{};
            const vk::PipelineColorBlendStateCreateInfo blend{
                .attachmentCount = static_cast<uint32_t>(blends.size()), .pAttachments = blends.data(),
            };
            constexpr std::array dynamics{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
            const vk::PipelineDynamicStateCreateInfo dynamic{
                .dynamicStateCount = static_cast<uint32_t>(dynamics.size()), .pDynamicStates = dynamics.data(),
            };
            const vk::PipelineRenderingCreateInfo rendering{
                .colorAttachmentCount = static_cast<uint32_t>(formats.size()), .pColorAttachmentFormats = formats.data(),
            };
            const vk::GraphicsPipelineCreateInfo create{
                .pNext = &rendering,
                .stageCount = static_cast<uint32_t>(stages.size()), .pStages = stages.data(),
                .pVertexInputState = &vertexInput, .pInputAssemblyState = &inputAssembly,
                .pViewportState = &viewport, .pRasterizationState = &rasterization,
                .pMultisampleState = &multisample, .pDepthStencilState = &depth,
                .pColorBlendState = &blend, .pDynamicState = &dynamic,
                .layout = *drawLayout_,
            };
            return vkDevice.createGraphicsPipeline(nullptr, create);
        };
        constexpr vk::ColorComponentFlags rgba = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                                                 vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
        const std::array maskFormats{kMaskFormat};
        const std::array maskBlend{vk::PipelineColorBlendAttachmentState{.blendEnable = false, .colorWriteMask = rgba}};
        maskPipeline_ = graphics(maskFragment, maskFormats, maskBlend);
        // Colour: premultiplied "over" (coverage saturates toward 1, the
        // albedo moves toward the deposit by what it adds). Wetness: max.
        // Without independent blending both take max, which still keeps the
        // strongest deposit per texel.
        const std::array splatFormats{kColorFormat, wetFormat_};
        const vk::PipelineColorBlendAttachmentState over{
            .blendEnable = true,
            .srcColorBlendFactor = vk::BlendFactor::eOne, .dstColorBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha,
            .colorBlendOp = vk::BlendOp::eAdd,
            .srcAlphaBlendFactor = vk::BlendFactor::eOne, .dstAlphaBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha,
            .alphaBlendOp = vk::BlendOp::eAdd, .colorWriteMask = rgba,
        };
        const vk::PipelineColorBlendAttachmentState max{
            .blendEnable = true,
            .srcColorBlendFactor = vk::BlendFactor::eOne, .dstColorBlendFactor = vk::BlendFactor::eOne,
            .colorBlendOp = vk::BlendOp::eMax,
            .srcAlphaBlendFactor = vk::BlendFactor::eOne, .dstAlphaBlendFactor = vk::BlendFactor::eOne,
            .alphaBlendOp = vk::BlendOp::eMax, .colorWriteMask = rgba,
        };
        const std::array splatBlend{device_.capabilities().independentBlend ? over : max, max};
        splatPipeline_ = graphics(splatFragment, splatFormats, splatBlend);
        updatePipeline_ = vkDevice.createComputePipeline(nullptr, vk::ComputePipelineCreateInfo{
            .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = updateCompute, .pName = "main"},
            .layout = *updatePipelineLayout_,
        });

        // The impact buffers and the default (no atlas) set.
        const std::array sharedSizes{
            vk::DescriptorPoolSize{.type = vk::DescriptorType::eStorageBuffer, .descriptorCount = kSlots},
            vk::DescriptorPoolSize{.type = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = 2},
        };
        sharedPool_ = vkDevice.createDescriptorPool(vk::DescriptorPoolCreateInfo{
            .maxSets = kSlots + 1, .poolSizeCount = static_cast<uint32_t>(sharedSizes.size()), .pPoolSizes = sharedSizes.data(),
        });
        const auto &d = dispatcher();
        const vk::Device handle = *vkDevice;
        constexpr vk::DeviceSize impactBytes = sizeof(GpuImpact) * kMaxImpactsPerFrame;
        for (ImpactSlot &slot : impactSlots_) {
            auto allocation = util::vulkan::createBuffer(
                device_, impactBytes, vk::BufferUsageFlagBits::eStorageBuffer,
                vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
            slot.buffer = std::move(allocation.buffer);
            slot.memory = std::move(allocation.memory);
            slot.mapped = slot.memory.mapMemory(0, impactBytes);
            const vk::DescriptorSetAllocateInfo allocate{.descriptorPool = *sharedPool_, .descriptorSetCount = 1,
                                                         .pSetLayouts = &impactSetLayout};
            if (handle.allocateDescriptorSets(&allocate, &slot.set, d) != vk::Result::eSuccess)
                throw std::runtime_error("could not allocate a stain impact set");
            const vk::DescriptorBufferInfo info{.buffer = *slot.buffer, .offset = 0, .range = impactBytes};
            const vk::WriteDescriptorSet write{.dstSet = slot.set, .dstBinding = 0, .descriptorCount = 1,
                                               .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &info};
            handle.updateDescriptorSets(1, &write, 0, nullptr, d);
        }
        defaultColor_ = makeImage(1, kColorFormat, vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst);
        defaultWet_ = makeImage(1, kMaskFormat, vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst);
        const vk::DescriptorSetLayout sampleSetLayout = *sampleLayout_;
        const vk::DescriptorSetAllocateInfo allocate{.descriptorPool = *sharedPool_, .descriptorSetCount = 1,
                                                     .pSetLayouts = &sampleSetLayout};
        if (handle.allocateDescriptorSets(&allocate, &defaultSet_, d) != vk::Result::eSuccess)
            throw std::runtime_error("could not allocate the default stain set");
        const std::array infos{
            vk::DescriptorImageInfo{.sampler = *linearSampler_, .imageView = *defaultColor_.view,
                                    .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
            vk::DescriptorImageInfo{.sampler = *linearSampler_, .imageView = *defaultWet_.view,
                                    .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
        };
        const std::array writes{
            vk::WriteDescriptorSet{.dstSet = defaultSet_, .dstBinding = 0, .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &infos[0]},
            vk::WriteDescriptorSet{.dstSet = defaultSet_, .dstBinding = 1, .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &infos[1]},
        };
        handle.updateDescriptorSets(static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr, d);
    }

    StainAtlases::~StainAtlases() = default;

    StainAtlases::Image StainAtlases::makeImage(const uint32_t size, const vk::Format format,
                                                const vk::ImageUsageFlags usage) const {
        const vk::raii::Device &vkDevice = device_.getDevice();
        Image image;
        image.image = vkDevice.createImage(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D, .format = format, .extent = {size, size, 1}, .mipLevels = 1,
            .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1, .tiling = vk::ImageTiling::eOptimal,
            .usage = usage, .sharingMode = vk::SharingMode::eExclusive, .initialLayout = vk::ImageLayout::eUndefined,
        });
        const vk::MemoryRequirements requirements = image.image.getMemoryRequirements();
        image.memory = vkDevice.allocateMemory(vk::MemoryAllocateInfo{
            .allocationSize = requirements.size,
            .memoryTypeIndex = util::vulkan::findMemoryType(device_, requirements.memoryTypeBits,
                                                            vk::MemoryPropertyFlagBits::eDeviceLocal),
        });
        image.image.bindMemory(*image.memory, 0);
        image.view = vkDevice.createImageView(vk::ImageViewCreateInfo{
            .image = *image.image, .viewType = vk::ImageViewType::e2D, .format = format, .subresourceRange = kColorRange,
        });
        return image;
    }

    std::unique_ptr<StainAtlases::Atlas> StainAtlases::makeAtlas(const uint64_t surface, const uint32_t resolution,
                                                                 const double now) const {
        using U = vk::ImageUsageFlagBits;
        const vk::ImageUsageFlags usage = U::eColorAttachment | U::eStorage | U::eSampled | U::eTransferDst | U::eTransferSrc;
        auto atlas = std::make_unique<Atlas>();
        atlas->resolution = resolution;
        for (uint32_t k = 0; k < 2; ++k) {
            atlas->color[k] = makeImage(resolution, kColorFormat, usage);
            atlas->wet[k] = makeImage(resolution, wetFormat_, usage);
        }
        atlas->mask = makeImage(resolution, kMaskFormat, U::eColorAttachment | U::eSampled | U::eTransferSrc);

        const vk::raii::Device &vkDevice = device_.getDevice();
        const std::array sizes{
            vk::DescriptorPoolSize{.type = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = 10},
            vk::DescriptorPoolSize{.type = vk::DescriptorType::eStorageImage, .descriptorCount = 4},
        };
        atlas->pool = vkDevice.createDescriptorPool(vk::DescriptorPoolCreateInfo{
            .maxSets = 4, .poolSizeCount = static_cast<uint32_t>(sizes.size()), .pPoolSizes = sizes.data(),
        });
        const auto &d = dispatcher();
        const vk::Device handle = *vkDevice;
        const std::array layouts{*sampleLayout_, *sampleLayout_, *updateSetLayout_, *updateSetLayout_};
        std::array<vk::DescriptorSet, 4> sets{};
        const vk::DescriptorSetAllocateInfo allocate{.descriptorPool = *atlas->pool,
                                                     .descriptorSetCount = static_cast<uint32_t>(layouts.size()),
                                                     .pSetLayouts = layouts.data()};
        if (handle.allocateDescriptorSets(&allocate, sets.data(), d) != vk::Result::eSuccess)
            throw std::runtime_error("could not allocate stain atlas sets");
        atlas->sample = {sets[0], sets[1]};
        atlas->update = {sets[2], sets[3]};
        constexpr vk::ImageLayout read = vk::ImageLayout::eShaderReadOnlyOptimal;
        for (uint32_t k = 0; k < 2; ++k) {
            const uint32_t other = 1 - k;
            const std::array<vk::DescriptorImageInfo, 7> infos{{
                {.sampler = *linearSampler_, .imageView = *atlas->color[k].view, .imageLayout = read},
                {.sampler = *linearSampler_, .imageView = *atlas->wet[k].view, .imageLayout = read},
                {.sampler = *nearestSampler_, .imageView = *atlas->color[k].view, .imageLayout = read},
                {.sampler = *nearestSampler_, .imageView = *atlas->wet[k].view, .imageLayout = read},
                {.sampler = *nearestSampler_, .imageView = *atlas->mask.view, .imageLayout = read},
                {.imageView = *atlas->color[other].view, .imageLayout = vk::ImageLayout::eGeneral},
                {.imageView = *atlas->wet[other].view, .imageLayout = vk::ImageLayout::eGeneral},
            }};
            std::array<vk::WriteDescriptorSet, 7> writes{};
            for (uint32_t i = 0; i < writes.size(); ++i) {
                const bool sample = i < 2;
                writes[i] = vk::WriteDescriptorSet{
                    .dstSet = sample ? atlas->sample[k] : atlas->update[k],
                    .dstBinding = sample ? i : i - 2,
                    .descriptorCount = 1,
                    .descriptorType = i < 5 ? vk::DescriptorType::eCombinedImageSampler : vk::DescriptorType::eStorageImage,
                    .pImageInfo = &infos[i],
                };
            }
            handle.updateDescriptorSets(static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr, d);
        }
        atlas->lastSeen = now;
        atlas->lastUpdate = now;
        atlas->nextUpdate = now + kUpdateInterval * stagger(surface);
        return atlas;
    }

    void StainAtlases::transition(const vk::CommandBuffer commands, Image &image, const vk::ImageLayout layout,
                                  const vk::PipelineStageFlags stage, const vk::AccessFlags access,
                                  const bool discard) const {
        const vk::ImageMemoryBarrier barrier{
            .srcAccessMask = image.access, .dstAccessMask = access,
            .oldLayout = discard ? vk::ImageLayout::eUndefined : image.layout, .newLayout = layout,
            .srcQueueFamilyIndex = vk::QueueFamilyIgnored, .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
            .image = *image.image, .subresourceRange = kColorRange,
        };
        commands.pipelineBarrier(image.stage, stage, {}, 0, nullptr, 0, nullptr, 1, &barrier, dispatcher());
        image.layout = layout;
        image.stage = stage;
        image.access = access;
    }

    void StainAtlases::clearImage(const vk::CommandBuffer commands, Image &image) const {
        transition(commands, image, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits::eTransfer,
                   vk::AccessFlagBits::eTransferWrite, true);
        const vk::ClearColorValue zero{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}};
        commands.clearColorImage(*image.image, vk::ImageLayout::eTransferDstOptimal, &zero, 1, &kColorRange, dispatcher());
    }

    void StainAtlases::drawMask(const vk::CommandBuffer commands, Atlas &atlas, const Draw &draw) const {
        const auto &d = dispatcher();
        transition(commands, atlas.mask, vk::ImageLayout::eColorAttachmentOptimal,
                   vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite, true);
        const vk::RenderingAttachmentInfo attachment{
            .imageView = *atlas.mask.view, .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .loadOp = vk::AttachmentLoadOp::eClear, .storeOp = vk::AttachmentStoreOp::eStore,
            .clearValue = vk::ClearValue{.color = {.float32 = std::array<float, 4>{0, 0, 0, 0}}},
        };
        const vk::Rect2D area{{0, 0}, {atlas.resolution, atlas.resolution}};
        const vk::RenderingInfo rendering{.renderArea = area, .layerCount = 1, .colorAttachmentCount = 1,
                                          .pColorAttachments = &attachment};
        commands.beginRendering(&rendering, d);
        const vk::Viewport viewport{0.0f, 0.0f, static_cast<float>(atlas.resolution),
                                    static_cast<float>(atlas.resolution), 0.0f, 1.0f};
        commands.setViewport(0, 1, &viewport, d);
        commands.setScissor(0, 1, &area, d);
        commands.bindPipeline(vk::PipelineBindPoint::eGraphics, *maskPipeline_, d);
        commands.bindVertexBuffers(0, 1, &draw.vertexBuffer, &draw.vertexOffset, d);
        commands.bindIndexBuffer(draw.indexBuffer, 0, vk::IndexType::eUint32, d);
        const SplatPush push{.scale = glm::vec4{draw.scale, 0.0f}, .range = glm::uvec4{0}};
        commands.pushConstants(*drawLayout_, vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment, 0,
                               sizeof(push), &push, d);
        for (const types::MeshPrimitiveData &primitive : draw.primitives)
            commands.drawIndexed(primitive.indexCount, 1, primitive.firstIndex, 0, 0, d);
        commands.endRendering(d);
    }

    void StainAtlases::drawSplat(const vk::CommandBuffer commands, Atlas &atlas, const Draw &draw, const uint32_t slot,
                                 const uint32_t first, const uint32_t count) const {
        const auto &d = dispatcher();
        Image &color = atlas.color[atlas.current];
        Image &wet = atlas.wet[atlas.current];
        constexpr vk::AccessFlags attachmentAccess =
            vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite;
        transition(commands, color, vk::ImageLayout::eColorAttachmentOptimal,
                   vk::PipelineStageFlagBits::eColorAttachmentOutput, attachmentAccess);
        transition(commands, wet, vk::ImageLayout::eColorAttachmentOptimal,
                   vk::PipelineStageFlagBits::eColorAttachmentOutput, attachmentAccess);
        const std::array attachments{
            vk::RenderingAttachmentInfo{.imageView = *color.view, .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
                                        .loadOp = vk::AttachmentLoadOp::eLoad, .storeOp = vk::AttachmentStoreOp::eStore},
            vk::RenderingAttachmentInfo{.imageView = *wet.view, .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
                                        .loadOp = vk::AttachmentLoadOp::eLoad, .storeOp = vk::AttachmentStoreOp::eStore},
        };
        const vk::Rect2D area{{0, 0}, {atlas.resolution, atlas.resolution}};
        const vk::RenderingInfo rendering{.renderArea = area, .layerCount = 1,
                                          .colorAttachmentCount = static_cast<uint32_t>(attachments.size()),
                                          .pColorAttachments = attachments.data()};
        commands.beginRendering(&rendering, d);
        const vk::Viewport viewport{0.0f, 0.0f, static_cast<float>(atlas.resolution),
                                    static_cast<float>(atlas.resolution), 0.0f, 1.0f};
        commands.setViewport(0, 1, &viewport, d);
        commands.setScissor(0, 1, &area, d);
        commands.bindPipeline(vk::PipelineBindPoint::eGraphics, *splatPipeline_, d);
        const vk::DescriptorSet impactSet = impactSlots_[slot].set;
        commands.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *drawLayout_, 0, 1, &impactSet, 0, nullptr, d);
        commands.bindVertexBuffers(0, 1, &draw.vertexBuffer, &draw.vertexOffset, d);
        commands.bindIndexBuffer(draw.indexBuffer, 0, vk::IndexType::eUint32, d);
        for (uint32_t done = 0; done < count; done += kMaxImpactsPerDraw) {
            const SplatPush push{.scale = glm::vec4{draw.scale, 0.0f},
                                 .range = glm::uvec4{first + done, std::min(kMaxImpactsPerDraw, count - done), 0, 0}};
            commands.pushConstants(*drawLayout_, vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                                   0, sizeof(push), &push, d);
            for (const types::MeshPrimitiveData &primitive : draw.primitives)
                commands.drawIndexed(primitive.indexCount, 1, primitive.firstIndex, 0, 0, d);
        }
        commands.endRendering(d);
    }

    void StainAtlases::update(const vk::CommandBuffer commands, Atlas &atlas, const double now) const {
        const auto &d = dispatcher();
        const uint32_t from = atlas.current;
        const uint32_t to = 1 - from;
        for (Image *image : {&atlas.color[from], &atlas.wet[from], &atlas.mask})
            if (image->layout != vk::ImageLayout::eShaderReadOnlyOptimal)
                transition(commands, *image, vk::ImageLayout::eShaderReadOnlyOptimal, kSampledStages,
                           vk::AccessFlagBits::eShaderRead);
        // Every texel of the target is written: its old contents can go.
        for (Image *image : {&atlas.color[to], &atlas.wet[to]})
            transition(commands, *image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits::eComputeShader,
                       vk::AccessFlagBits::eShaderWrite, true);
        commands.bindPipeline(vk::PipelineBindPoint::eCompute, *updatePipeline_, d);
        commands.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *updatePipelineLayout_, 0, 1, &atlas.update[from],
                                    0, nullptr, d);
        // Wet blood dries in ~10 s on skin; soaked into absorbent cloth it
        // stays wet longer.
        const float absorbency = std::clamp(atlas.absorbency, 0.0f, 1.0f);
        const UpdatePush push{
            .dt = static_cast<float>(std::clamp(now - atlas.lastUpdate, 0.0, 0.5)),
            .absorbency = absorbency,
            .dryRate = 1.0f - 0.667f * absorbency,
            .size = static_cast<int32_t>(atlas.resolution),
        };
        commands.pushConstants(*updatePipelineLayout_, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push, d);
        const uint32_t groups = (atlas.resolution + 7) / 8;
        commands.dispatch(groups, groups, 1, d);
        // Wicking mixes neighbours and cannot raise the maximum. Both wet
        // formats round to UNORM8. Leave a guard below the half-texel tie.
        // The slowest texel's loss bounds how much of the wettest one is left.
        const int dried = static_cast<int>(atlas.slowestRate * push.dryRate * push.dt * 255.0f + 0.49f);
        atlas.gutterDirty = atlas.wetBound > 0;
        atlas.wetBound = std::max(0, atlas.wetBound - dried);
        atlas.current = to;
        atlas.lastUpdate = now;
        atlas.nextUpdate = now + kUpdateInterval;
    }

    void StainAtlases::record(const vk::CommandBuffer commands, const uint32_t slot, const std::span<const Draw> draws,
                              const double now) {
        ++recordCount_;
        // Atlases evicted kSlots records ago: no frame in flight can still use them.
        std::erase_if(retired_, [&](const Retired &old) { return old.until <= recordCount_; });
        const auto retire = [&](std::unordered_map<uint64_t, std::unique_ptr<Atlas>>::iterator it) {
            retired_.push_back({.atlas = std::move(it->second), .until = recordCount_ + kSlots});
            return atlases_.erase(it);
        };
        if (!defaultsCleared_) {
            for (Image *image : {&defaultColor_, &defaultWet_}) {
                clearImage(commands, *image);
                transition(commands, *image, vk::ImageLayout::eShaderReadOnlyOptimal, kSampledStages,
                           vk::AccessFlagBits::eShaderRead);
            }
            defaultsCleared_ = true;
        }

        const uint32_t impactSlot = slot % kSlots;
        auto *gpu = static_cast<GpuImpact *>(impactSlots_[impactSlot].mapped);
        uint32_t used = 0;
        for (const Draw &draw : draws) {
            if (draw.surface == 0 || draw.resolution == 0)
                continue;
            auto found = atlases_.find(draw.surface);
            if (found != atlases_.end() && found->second->resolution != draw.resolution) {
                retire(found);
                found = atlases_.end();
            }
            if (found == atlases_.end()) {
                // A hidden part's atlas only stays alive; one is made from a drawn mesh.
                if (!draw.vertexBuffer || !draw.indexBuffer || draw.primitives.empty())
                    continue;
                found = atlases_.emplace(draw.surface, makeAtlas(draw.surface, draw.resolution, now)).first;
                for (uint32_t k = 0; k < 2; ++k) {
                    clearImage(commands, found->second->color[k]);
                    clearImage(commands, found->second->wet[k]);
                }
            }
            Atlas &atlas = *found->second;
            atlas.lastSeen = now;
            atlas.absorbency = draw.absorbency;
            if (!draw.vertexBuffer || !draw.indexBuffer || draw.primitives.empty())
                continue;
            if (draw.clear) {
                atlas.wetBound = 0;
                atlas.slowestRate = kDryRateScale;
                atlas.gutterDirty = false;
                for (uint32_t k = 0; k < 2; ++k) {
                    clearImage(commands, atlas.color[k]);
                    clearImage(commands, atlas.wet[k]);
                }
            }
            if (!atlas.masked || atlas.meshKey != draw.meshKey) {
                atlas.gutterDirty = atlas.masked && !draw.clear;
                drawMask(commands, atlas, draw);
                atlas.masked = true;
                atlas.meshKey = draw.meshKey;
            }
            const uint32_t count = std::min(static_cast<uint32_t>(draw.impacts.size()), kMaxImpactsPerFrame - used);
            if (count == 0)
                continue;
            for (uint32_t i = 0; i < count; ++i) {
                const StainImpact &impact = draw.impacts[i];
                // Seed the ragged edge from where it landed, so two impacts
                // never share an outline.
                const float seed = std::fmod(std::abs(impact.localPoint.x * 12.9898f + impact.localPoint.y * 78.233f +
                                                      impact.localPoint.z * 37.719f + static_cast<float>(i) * 0.371f),
                                             1.0f);
                gpu[used + i] = GpuImpact{
                    .pointRadius = glm::vec4{impact.localPoint * draw.scale, impact.radius},
                    .colorAmount = glm::vec4{glm::clamp(impact.color, 0.0f, 1.0f), std::clamp(impact.amount, 0.0f, 1.0f)},
                    .wetSeed = glm::vec4{std::clamp(impact.wetness, 0.0f, 1.0f), seed, 0.0f, 0.0f},
                    .dryParams = glm::vec4{std::clamp(impact.residue, 0.0f, 1.0f), std::clamp(impact.clot, 0.0f, 1.0f),
                                           std::clamp(impact.dryRate / kDryRateScale, 1.0f / 255.0f, 1.0f), 0.0f},
                };
                // The slowest a texel here dries, for when an idle atlas can be left be.
                atlas.slowestRate = std::min(atlas.slowestRate, std::max(impact.dryRate, kDryRateScale / 255.0f));
            }
            drawSplat(commands, atlas, draw, impactSlot, used, count);
            atlas.wetBound = 255;
            used += count;
        }

        for (auto it = atlases_.begin(); it != atlases_.end();) {
            Atlas &atlas = *it->second;
            if (now - atlas.lastSeen > kEvictSeconds) {
                it = retire(it);
                continue;
            }
            if (atlas.masked && now >= atlas.nextUpdate) {
                if (atlas.wetBound > 0 || atlas.gutterDirty)
                    update(commands, atlas, now);
                else {
                    // Keep the same stagger and dt for the next impact.
                    atlas.lastUpdate = now;
                    atlas.nextUpdate = now + kUpdateInterval;
                }
            }
            // Everything the frame's fragment shaders (and the next update) read.
            for (Image *image : {&atlas.color[atlas.current], &atlas.wet[atlas.current], &atlas.mask})
                if (image->layout != vk::ImageLayout::eShaderReadOnlyOptimal)
                    transition(commands, *image, vk::ImageLayout::eShaderReadOnlyOptimal, kSampledStages,
                               vk::AccessFlagBits::eShaderRead);
            ++it;
        }
    }

    vk::DescriptorSet StainAtlases::sampleSet(const uint64_t surface) const {
        if (surface == 0)
            return defaultSet_;
        const auto found = atlases_.find(surface);
        return found == atlases_.end() ? defaultSet_ : found->second->sample[found->second->current];
    }

    std::optional<StainAtlases::AtlasImages> StainAtlases::images(const uint64_t surface) const {
        const auto found = atlases_.find(surface);
        if (found == atlases_.end())
            return std::nullopt;
        const Atlas &atlas = *found->second;
        return AtlasImages{
            .color = *atlas.color[atlas.current].image,
            .wet = *atlas.wet[atlas.current].image,
            .mask = *atlas.mask.image,
            .wetFormat = wetFormat_,
            .resolution = atlas.resolution,
        };
    }
}
