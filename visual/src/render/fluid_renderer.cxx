#include "render/fluid_renderer.hxx"

#include <algorithm>
#include <cstring>
#include <cmath>
#include <limits>
#include <optional>
#include <utility>

#include "fluid/mpm_solver.hxx"
#include "render/fluid_anisotropy.hxx"
#include "util/vulkan.hxx"

namespace york::render {
    namespace {
        constexpr vk::Format kDistanceFormat = vk::Format::eR32Sfloat;
        // The liquid's front: forward distance and the front drop's width.
        constexpr vk::Format kSurfaceFormat = vk::Format::eR32G32Sfloat;
        constexpr vk::Format kThicknessFormat = vk::Format::eR16Sfloat;
        constexpr vk::Format kFilmFormat = vk::Format::eR16G16B16A16Sfloat;
        constexpr vk::Format kDepthFormat = vk::Format::eD32Sfloat;
        constexpr vk::Format kSceneFormat = RenderPipeline::kSceneColorFormat;
        // The widest one 1D filter pass reaches, in pixels (kMaxReach in
        // fluid_filter.frag).
        constexpr int kFilterReach = 24;
        // Pixels round a liquid's screen rectangle its passes also cover: a
        // filter pass reads kFilterReach either side of a surface pixel, and
        // every pixel it reads must have been written this frame.
        constexpr int kFilterMargin = kFilterReach + 2;
        // Pixels round it copied of the scene, for what refraction bends in.
        constexpr int kRefractionMargin = 64;
        // The narrow-range filter's parameters, in drop radii (the paper's
        // depth range delta = 10 r and edge pull mu = r), and its sigma per
        // unit of the liquid's Smoothing.
        constexpr float kFilterRangeRadii = 10.0f;
        constexpr float kFilterPullRadii = 1.0f;
        constexpr float kFilterSigmaPerSmoothing = 0.5f;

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

        // Union projected footprints, not world bounds. A single drop behind
        // the eye used to turn a small visible splash into full-screen passes.
        class ScreenCoverage {
        public:
            explicit ScreenCoverage(const glm::mat4 &vp) : vp_{vp} {
                for (int i = 0; i < 4; ++i)
                    scale_[i] = glm::length(glm::vec3{vp[0][i], vp[1][i], vp[2][i]});
            }

            void add(glm::vec3 centre, float radius) {
                const glm::vec4 c = vp_ * glm::vec4{centre, 1.0f};
                const glm::vec4 r = radius * scale_;
                const float farW = c.w + r.w;
                if (farW <= 0.0f || std::abs(c.x) > farW + r.x || std::abs(c.y) > farW + r.y)
                    return;
                // A sphere reaching the eye's plane (a GPU liquid's bounds
                // round the camera) projects without bound: the whole screen.
                const float nearW = c.w - r.w;
                if (nearW <= 1.0e-4f * farW) {
                    minimum_ = glm::vec2{-1.0f};
                    maximum_ = glm::vec2{1.0f};
                    return;
                }
                // For each axis the interval divided by positive W reaches
                // its extrema at one of the two W endpoints.
                const glm::vec2 lo{c - r}, hi{c + r};
                minimum_ = glm::min(minimum_, glm::min(lo / nearW, lo / farW));
                maximum_ = glm::max(maximum_, glm::max(hi / nearW, hi / farW));
            }

            // A box, far tighter than the sphere round it when it is flat: blood
            // on a floor. The part of its edges before the eye bounds what shows
            // of it, for the eye outside; from inside it is on the whole screen.
            void addBox(const glm::vec3 lo, const glm::vec3 hi) {
                constexpr float kNearest = 1.0e-3f;
                std::array<glm::vec4, 8> corners;
                for (int i = 0; i < 8; ++i)
                    corners[static_cast<std::size_t>(i)] =
                        vp_ * glm::vec4{(i & 1) != 0 ? hi.x : lo.x, (i & 2) != 0 ? hi.y : lo.y, (i & 4) != 0 ? hi.z : lo.z, 1.0f};
                const auto show = [this](const glm::vec4 &p) {
                    minimum_ = glm::min(minimum_, glm::vec2{p} / p.w);
                    maximum_ = glm::max(maximum_, glm::vec2{p} / p.w);
                };
                // Cut by the eye's plane the box can reach the sides of the
                // screen between its edges: those are then found by the cut.
                for (int i = 0; i < 8; ++i) {
                    const glm::vec4 &a = corners[static_cast<std::size_t>(i)];
                    if (a.w >= kNearest)
                        show(a);
                    for (const int axis : {1, 2, 4}) {
                        const int j = i | axis;
                        if (j == i)
                            continue;
                        const glm::vec4 &b = corners[static_cast<std::size_t>(j)];
                        if ((a.w >= kNearest) != (b.w >= kNearest))
                            show(a + (b - a) * ((kNearest - a.w) / (b.w - a.w)));
                    }
                }
            }

            std::optional<vk::Rect2D> rect(vk::Extent2D extent) const {
                // Kept on screen before it becomes pixels: a footprint many
                // screens wide would overflow the integer rectangle.
                const glm::vec2 minimum = glm::max(minimum_, glm::vec2{-1.0f});
                const glm::vec2 maximum = glm::min(maximum_, glm::vec2{1.0f});
                if (minimum.x > maximum.x || minimum.y > maximum.y) return std::nullopt;
                const glm::vec2 size{static_cast<float>(extent.width), static_cast<float>(extent.height)};
                const glm::vec2 lo = (glm::vec2{minimum.x, -maximum.y} * 0.5f + 0.5f) * size;
                const glm::vec2 hi = (glm::vec2{maximum.x, -minimum.y} * 0.5f + 0.5f) * size;
                const glm::ivec2 start{glm::floor(lo)};
                const glm::uvec2 pixels{glm::min(glm::ceil(hi) + 1.0f, size) - glm::floor(lo)};
                return vk::Rect2D{{start.x, start.y}, {pixels.x, pixels.y}};
            }

        private:
            glm::mat4 vp_;
            glm::vec4 scale_;
            glm::vec2 minimum_{std::numeric_limits<float>::max()}, maximum_{std::numeric_limits<float>::lowest()};
        };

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

        // The scene's depth from the sampled read-only layout its later
        // passes read it in, to an attachment the liquid writes, or back.
        void depthBarrier(vk::raii::CommandBuffer &commandBuffer, const vk::Image depth, const bool toWrite) {
            constexpr auto tests = vk::PipelineStageFlagBits::eEarlyFragmentTests |
                                   vk::PipelineStageFlagBits::eLateFragmentTests;
            constexpr auto readWrite = vk::AccessFlagBits::eDepthStencilAttachmentRead |
                                       vk::AccessFlagBits::eDepthStencilAttachmentWrite;
            if (toWrite)
                barrier(commandBuffer, depth, vk::ImageLayout::eDepthStencilReadOnlyOptimal,
                        vk::ImageLayout::eDepthStencilAttachmentOptimal,
                        tests | vk::PipelineStageFlagBits::eFragmentShader,
                        vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eDepthStencilAttachmentRead, tests,
                        readWrite, vk::ImageAspectFlagBits::eDepth);
            else
                barrier(commandBuffer, depth, vk::ImageLayout::eDepthStencilAttachmentOptimal,
                        vk::ImageLayout::eDepthStencilReadOnlyOptimal, tests, readWrite,
                        tests | vk::PipelineStageFlagBits::eFragmentShader,
                        vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eDepthStencilAttachmentRead,
                        vk::ImageAspectFlagBits::eDepth);
        }

        vk::PipelineColorBlendAttachmentState blendState(const bool additive) {
            return vk::PipelineColorBlendAttachmentState{
                .blendEnable = additive,
                .srcColorBlendFactor = vk::BlendFactor::eOne, .dstColorBlendFactor = vk::BlendFactor::eOne,
                .colorBlendOp = vk::BlendOp::eAdd,
                .srcAlphaBlendFactor = vk::BlendFactor::eOne, .dstAlphaBlendFactor = vk::BlendFactor::eOne,
                .alphaBlendOp = vk::BlendOp::eAdd,
                .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                                  vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
            };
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
        compute_ = std::make_unique<compute::Context>(device_, pipeline_.shaderProvider(), pipeline_.shaderDirectory());
        createLayouts();
        createPipelines();
        // The liquid's kernels, built in the background from the start: the
        // first blood of a game (its first frame of solving and drawing a
        // liquid) otherwise compiles them all at once, a second-long stall.
        std::vector<compute::KernelSpec> kernels = fluid::MpmSolver::kernels();
        const auto drawing = FluidAnisotropy::kernels();
        kernels.insert(kernels.end(), drawing.begin(), drawing.end());
        const auto surface = fluid::SurfaceLayer::kernels();
        kernels.insert(kernels.end(), surface.begin(), surface.end());
        compute_->prewarm(kernels);
    }

    FluidRenderer::~FluidRenderer() = default;

    void FluidRenderer::createLayouts() {
        const auto samplers = [&](const uint32_t count) {
            std::array<vk::DescriptorSetLayoutBinding, 4> bindings{};
            for (uint32_t binding = 0; binding < count; ++binding)
                bindings[binding] = vk::DescriptorSetLayoutBinding{
                    .binding = binding, .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                    .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment,
                };
            return device_.getDevice().createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo{
                .bindingCount = count, .pBindings = bindings.data(),
            });
        };
        singleLayout_ = samplers(1);
        // opaque distance, thickness, scene copy, filtered surface
        compositeLayout_ = samplers(4);
        stainCompositeSetLayout_ = samplers(3);
        {
            // The surface layer's cells, read by the pool film pass.
            const vk::DescriptorSetLayoutBinding cells{
                .binding = 0, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eFragment,
            };
            surfaceSetLayout_ = device_.getDevice().createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo{
                .bindingCount = 1, .pBindings = &cells,
            });
        }
        // The particles (binding 0) and the ellipsoids they are drawn as (1).
        std::array<vk::DescriptorSetLayoutBinding, 2> particles{};
        for (uint32_t binding = 0; binding < particles.size(); ++binding)
            particles[binding] = vk::DescriptorSetLayoutBinding{
                .binding = binding, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eVertex,
            };
        particleLayout_ = device_.getDevice().createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo{
            .bindingCount = static_cast<uint32_t>(particles.size()), .pBindings = particles.data(),
        });
        // Per slot: the particles and the spray; samplers: the scene depth,
        // the opaque distance, the distance and two filter targets (one
        // each), the composite (four) and the stain composite (three).
        const std::array sizes{
            vk::DescriptorPoolSize{.type = vk::DescriptorType::eCombinedImageSampler,
                                   .descriptorCount = kSlots * (5 + 4 + 3)},
            vk::DescriptorPoolSize{.type = vk::DescriptorType::eStorageBuffer, .descriptorCount = kSlots * 5},
        };
        pool_ = device_.getDevice().createDescriptorPool(vk::DescriptorPoolCreateInfo{
            .flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
            .maxSets = kSlots * 10, .poolSizeCount = static_cast<uint32_t>(sizes.size()), .pPoolSizes = sizes.data(),
        });

        const auto layout = [&](const std::initializer_list<vk::DescriptorSetLayout> sets,
                                const vk::ShaderStageFlags stages, const uint32_t size) {
            const std::vector<vk::DescriptorSetLayout> list{sets};
            const vk::PushConstantRange push{.stageFlags = stages, .offset = 0, .size = size};
            return device_.getDevice().createPipelineLayout(vk::PipelineLayoutCreateInfo{
                .setLayoutCount = static_cast<uint32_t>(list.size()), .pSetLayouts = list.data(),
                .pushConstantRangeCount = 1, .pPushConstantRanges = &push,
            });
        };
        constexpr auto both = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment;
        const vk::DescriptorSetLayout frame = *pipeline_.getDescriptorSetLayout();
        // Particle passes: the frame set (camera), the particles, the opaque
        // distance. The composite and the sprites: the same with the
        // composite's samplers as set 2.
        splatLayout_ = layout({frame, *particleLayout_, *singleLayout_}, both, sizeof(LiquidConstants));
        spriteLayout_ = layout({frame, *particleLayout_, *compositeLayout_}, both, sizeof(LiquidConstants));
        fullscreenLayout_ = layout({*singleLayout_}, vk::ShaderStageFlagBits::eFragment, sizeof(LiquidConstants));
        shadowLayout_ = layout({frame, *particleLayout_}, vk::ShaderStageFlagBits::eVertex, sizeof(ShadowConstants));
        // The stain passes read the renderer's frame set (set 0) too.
        stainLayout_ = layout({frame, *singleLayout_}, vk::ShaderStageFlagBits::eFragment, sizeof(StainConstants));
        stainCompositeLayout_ = layout({frame, *stainCompositeSetLayout_}, vk::ShaderStageFlagBits::eFragment,
                                       sizeof(StainCompositeConstants));
        poolLayout_ = layout({frame, *singleLayout_, *surfaceSetLayout_}, vk::ShaderStageFlagBits::eFragment,
                             sizeof(PoolConstants));
    }

    namespace {
        constexpr vk::VertexInputBindingDescription kSegmentBinding{
            .binding = 0, .stride = sizeof(FluidSegment), .inputRate = vk::VertexInputRate::eInstance,
        };
        constexpr std::array kSegmentAttributes{
            vk::VertexInputAttributeDescription{.location = 0, .binding = 0, .format = vk::Format::eR32G32B32A32Sfloat,
                                                .offset = offsetof(FluidSegment, a)},
            vk::VertexInputAttributeDescription{.location = 1, .binding = 0, .format = vk::Format::eR32G32B32A32Sfloat,
                                                .offset = offsetof(FluidSegment, b)},
            vk::VertexInputAttributeDescription{.location = 2, .binding = 0, .format = vk::Format::eR32G32B32A32Sfloat,
                                                .offset = offsetof(FluidSegment, params)},
        };
        constexpr vk::PipelineVertexInputStateCreateInfo kSegmentInput{
            .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &kSegmentBinding,
            .vertexAttributeDescriptionCount = static_cast<uint32_t>(kSegmentAttributes.size()),
            .pVertexAttributeDescriptions = kSegmentAttributes.data(),
        };
        constexpr vk::VertexInputBindingDescription kSheetBinding{
            .binding = 0, .stride = sizeof(FluidSheetVertex), .inputRate = vk::VertexInputRate::eVertex,
        };
        constexpr std::array kSheetAttributes{
            vk::VertexInputAttributeDescription{.location = 0, .binding = 0, .format = vk::Format::eR32G32B32A32Sfloat,
                                                .offset = offsetof(FluidSheetVertex, position)},
            vk::VertexInputAttributeDescription{.location = 1, .binding = 0, .format = vk::Format::eR32G32B32A32Sfloat,
                                                .offset = offsetof(FluidSheetVertex, normal)},
        };
        constexpr vk::PipelineVertexInputStateCreateInfo kSheetInput{
            .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &kSheetBinding,
            .vertexAttributeDescriptionCount = static_cast<uint32_t>(kSheetAttributes.size()),
            .pVertexAttributeDescriptions = kSheetAttributes.data(),
        };
    }

    void FluidRenderer::uploadSegments(Slot &slot, const RenderFrame &frame) const {
        if (slot.segmentsUploaded)
            return;
        slot.segmentsUploaded = true;
        std::size_t corners = 0;
        for (const FluidDraw &fluid : frame.fluids)
            corners += fluid.sheets.size();
        if (corners > 0) {
            reserve(slot.sheets, corners * sizeof(FluidSheetVertex), vk::BufferUsageFlagBits::eVertexBuffer);
            auto *to = static_cast<std::byte *>(slot.sheets.mapped);
            for (const FluidDraw &fluid : frame.fluids) {
                if (!fluid.sheets.empty())
                    std::memcpy(to, fluid.sheets.data(), fluid.sheets.size_bytes());
                to += fluid.sheets.size_bytes();
            }
        }
        std::size_t total = 0;
        for (const FluidDraw &fluid : frame.fluids)
            total += fluid.threads.size() + fluid.trails.size();
        if (total == 0)
            return;
        reserve(slot.segments, total * sizeof(FluidSegment), vk::BufferUsageFlagBits::eVertexBuffer);
        auto *out = static_cast<std::byte *>(slot.segments.mapped);
        const auto put = [&out](const std::span<const FluidSegment> segments) {
            if (!segments.empty())
                std::memcpy(out, segments.data(), segments.size_bytes());
            out += segments.size_bytes();
        };
        for (const FluidDraw &fluid : frame.fluids)
            put(fluid.threads);
        for (const FluidDraw &fluid : frame.fluids)
            put(fluid.trails);
    }

    vk::raii::Pipeline FluidRenderer::buildStain(const bool segments) const {
        const std::array stages{
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eVertex, .module = pipeline_.shaderModule(segments ? "fluid_trail.vert" : "fluid_stain.vert"),
                .pName = "main",
            },
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eFragment, .module = pipeline_.shaderModule(segments ? "fluid_trail.frag" : "fluid_stain.frag"),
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
        createInfo.pVertexInputState = segments ? &kSegmentInput : &vertexInput;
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

    vk::raii::Pipeline FluidRenderer::buildParticles(const char *vertex, const char *fragment, const vk::Format color,
                                                     const vk::Format depth, const bool additive,
                                                     const vk::raii::PipelineLayout &layout,
                                                     const bool segments, const bool sheets) const {
        const std::array stages{
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eVertex, .module = pipeline_.shaderModule(vertex), .pName = "main",
            },
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eFragment, .module = pipeline_.shaderModule(fragment),
                .pName = "main",
            },
        };
        // Vertex pulling: the particles come from a storage buffer.
        const vk::PipelineVertexInputStateCreateInfo vertexInput{};
        constexpr vk::PipelineInputAssemblyStateCreateInfo inputAssembly{.topology = vk::PrimitiveTopology::eTriangleList};
        constexpr vk::PipelineViewportStateCreateInfo viewportState{.viewportCount = 1, .scissorCount = 1};
        vk::PipelineRasterizationStateCreateInfo rasterization;
        rasterization.polygonMode = vk::PolygonMode::eFill;
        rasterization.cullMode = vk::CullModeFlagBits::eNone;
        rasterization.frontFace = vk::FrontFace::eCounterClockwise;
        rasterization.lineWidth = 1.0f;
        const bool shadow = color == vk::Format::eUndefined;
        // Shadow casters are pushed back like the scene's (shadow program).
        rasterization.depthBiasEnable = shadow;
        rasterization.depthBiasConstantFactor = 2.0f;
        rasterization.depthBiasSlopeFactor = 2.0f;
        constexpr vk::PipelineMultisampleStateCreateInfo multisample{.rasterizationSamples = vk::SampleCountFlagBits::e1};
        const bool depthTest = depth != vk::Format::eUndefined;
        const vk::PipelineDepthStencilStateCreateInfo depthStencil{
            .depthTestEnable = depthTest, .depthWriteEnable = depthTest, .depthCompareOp = vk::CompareOp::eLess,
        };
        vk::PipelineColorBlendAttachmentState blend = blendState(additive);
        if (segments || sheets) {
            // Threads: their outline is antialiased into what is behind.
            blend.blendEnable = true;
            blend.srcColorBlendFactor = vk::BlendFactor::eSrcAlpha;
            blend.dstColorBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha;
            blend.colorBlendOp = vk::BlendOp::eAdd;
            blend.srcAlphaBlendFactor = vk::BlendFactor::eZero;
            blend.dstAlphaBlendFactor = vk::BlendFactor::eOne;
            blend.alphaBlendOp = vk::BlendOp::eAdd;
        }
        const vk::PipelineColorBlendStateCreateInfo colorBlend{.attachmentCount = 1u,
                                                               .pAttachments = &blend};
        constexpr vk::DynamicState dynamicStates[]{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
        const vk::PipelineDynamicStateCreateInfo dynamic{
            .dynamicStateCount = static_cast<uint32_t>(std::size(dynamicStates)), .pDynamicStates = dynamicStates,
        };
        vk::PipelineRenderingCreateInfo rendering;
        // Shadow casters: undefined (RenderPipeline::depthOnlyRendering).
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachmentFormats = &color;
        rendering.depthAttachmentFormat = depth;

        vk::GraphicsPipelineCreateInfo createInfo;
        createInfo.pNext = &rendering;
        createInfo.stageCount = static_cast<uint32_t>(stages.size());
        createInfo.pStages = stages.data();
        createInfo.pVertexInputState = sheets ? &kSheetInput : segments ? &kSegmentInput : &vertexInput;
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

    vk::raii::Pipeline FluidRenderer::buildFullscreen(const char *fragment, const vk::Format format,
                                                      const vk::raii::PipelineLayout &layout,
                                                      const vk::Format depth, const bool keepDeepest) const {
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
        // With a depth attachment the fragment writes its own depth (the
        // liquid's surface), tested against the scene's.
        const bool depthTest = depth != vk::Format::eUndefined;
        const vk::PipelineDepthStencilStateCreateInfo depthStencil{
            .depthTestEnable = depthTest, .depthWriteEnable = depthTest, .depthCompareOp = vk::CompareOp::eLess,
        };
        vk::PipelineColorBlendAttachmentState blend = blendState(false);
        if (keepDeepest) {
            // A film pass: the deepest film at a pixel is kept (as the wall
            // runs' boxes are, fluid_stain.frag).
            blend.blendEnable = true;
            blend.colorBlendOp = vk::BlendOp::eMax;
            blend.alphaBlendOp = vk::BlendOp::eMax;
        }
        const vk::PipelineColorBlendStateCreateInfo colorBlend{.attachmentCount = 1, .pAttachments = &blend};
        constexpr vk::DynamicState dynamicStates[]{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
        const vk::PipelineDynamicStateCreateInfo dynamic{
            .dynamicStateCount = static_cast<uint32_t>(std::size(dynamicStates)), .pDynamicStates = dynamicStates,
        };
        vk::PipelineRenderingCreateInfo rendering;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachmentFormats = &format;
        rendering.depthAttachmentFormat = depth;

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
        const vk::Format sceneDepth = pipeline_.getDepthFormat();
        opaquePipeline_ = buildFullscreen("fluid_opaque.frag", kDistanceFormat, fullscreenLayout_);
        depthPipeline_ = buildParticles("fluid_particle.vert", "fluid_surface_depth.frag", kSurfaceFormat,
                                        kDepthFormat, false, splatLayout_);
        thicknessPipeline_ = buildParticles("fluid_particle.vert", "fluid_thickness.frag", kThicknessFormat,
                                            vk::Format::eUndefined, true, splatLayout_);
        filterPipeline_ = buildFullscreen("fluid_filter.frag", kSurfaceFormat, fullscreenLayout_);
        compositePipeline_ = buildFullscreen("fluid_composite.frag", kSceneFormat, spriteLayout_, sceneDepth);
        spritePipeline_ = buildParticles("fluid_particle.vert", "fluid_sprite.frag", kSceneFormat, sceneDepth, false,
                                         spriteLayout_);
        sheetPipeline_ = buildParticles("fluid_sheet.vert", "fluid_sheet.frag", kSceneFormat, sceneDepth, false,
                                        spriteLayout_, false, true);
        threadPipeline_ = buildParticles("fluid_thread.vert", "fluid_thread.frag", kSceneFormat, sceneDepth, false,
                                         spriteLayout_, true);
        sprayPipeline_ = buildParticles("fluid_spray.vert", "fluid_spray.frag", kSceneFormat, sceneDepth, false,
                                        spriteLayout_);
        shadowPipeline_ = buildParticles("fluid_shadow.vert", "fluid_shadow.frag", vk::Format::eUndefined,
                                         sceneDepth, false, shadowLayout_);
        stainPipeline_ = buildStain();
        trailPipeline_ = buildStain(true);
        stainCompositePipeline_ = buildFullscreen("fluid_stain_composite.frag", kSceneFormat, stainCompositeLayout_);
        poolPipeline_ = buildFullscreen("fluid_pool.frag", kFilmFormat, poolLayout_, vk::Format::eUndefined, true);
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
        slot.opaque = createImage(extent, kDistanceFormat, colorTarget, vk::ImageAspectFlagBits::eColor);
        slot.distance = createImage(extent, kSurfaceFormat, colorTarget, vk::ImageAspectFlagBits::eColor);
        slot.depth = createImage(extent, kDepthFormat, vk::ImageUsageFlagBits::eDepthStencilAttachment,
                                 vk::ImageAspectFlagBits::eDepth);
        slot.thickness = createImage(extent, kThicknessFormat, colorTarget, vk::ImageAspectFlagBits::eColor);
        slot.smoothA = createImage(extent, kSurfaceFormat, colorTarget, vk::ImageAspectFlagBits::eColor);
        slot.smoothB = createImage(extent, kSurfaceFormat, colorTarget, vk::ImageAspectFlagBits::eColor);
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
        if (!*slot.sceneDepthSet) {
            slot.sceneDepthSet = allocate(singleLayout_);
            slot.opaqueSet = allocate(singleLayout_);
            slot.distanceSet = allocate(singleLayout_);
            slot.smoothASet = allocate(singleLayout_);
            slot.smoothBSet = allocate(singleLayout_);
            slot.compositeSet = allocate(compositeLayout_);
            slot.stainCompositeSet = allocate(stainCompositeSetLayout_);
            slot.surfaceSet = allocate(surfaceSetLayout_);
        }
    }

    void FluidRenderer::reserve(Buffer &buffer, const vk::DeviceSize bytes, const vk::BufferUsageFlags usage) const {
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
            device_, capacity, usage,
            vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
        buffer.buffer = std::move(allocation.buffer);
        buffer.memory = std::move(allocation.memory);
        buffer.mapped = buffer.memory.mapMemory(0, capacity);
        buffer.capacity = capacity;
    }

    void FluidRenderer::writeSets(Slot &slot, const vk::ImageView depthView, const vk::ImageView,
                                  const vk::Sampler) {
        const vk::DescriptorImageInfo sceneDepth{*nearest_, depthView, vk::ImageLayout::eDepthStencilReadOnlyOptimal};
        const auto read = [&](const Image &image, const vk::raii::Sampler &sampler) {
            return vk::DescriptorImageInfo{*sampler, *image.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        };
        const vk::DescriptorImageInfo opaque = read(slot.opaque, nearest_);
        const vk::DescriptorImageInfo distance = read(slot.distance, nearest_);
        const vk::DescriptorImageInfo smoothA = read(slot.smoothA, nearest_);
        const vk::DescriptorImageInfo smoothB = read(slot.smoothB, nearest_);
        // The filter's last pass (the 2D clean-up) lands in smoothA.
        const std::array composite{opaque, read(slot.thickness, nearest_), read(slot.copy, linear_), smoothA};
        const std::array stainComposite{read(slot.film, nearest_), read(slot.copy, nearest_), sceneDepth};
        const auto write = [](const vk::raii::DescriptorSet &set, const uint32_t binding,
                              const vk::DescriptorImageInfo &info) {
            return vk::WriteDescriptorSet{.dstSet = *set, .dstBinding = binding, .descriptorCount = 1,
                                          .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                                          .pImageInfo = &info};
        };
        std::vector<vk::WriteDescriptorSet> writes{
            write(slot.sceneDepthSet, 0, sceneDepth), write(slot.opaqueSet, 0, opaque),
            write(slot.distanceSet, 0, distance), write(slot.smoothASet, 0, smoothA),
            write(slot.smoothBSet, 0, smoothB),
        };
        for (uint32_t binding = 0; binding < composite.size(); ++binding)
            writes.push_back(write(slot.compositeSet, binding, composite[binding]));
        for (uint32_t binding = 0; binding < stainComposite.size(); ++binding)
            writes.push_back(write(slot.stainCompositeSet, binding, stainComposite[binding]));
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

    void FluidRenderer::beginCompute(const uint32_t slotIndex) {
        // This slot's fence has signalled: its descriptor sets from last time
        // are free (the GPU liquid's and the anisotropy pre-pass's).
        compute_->beginFrame(slotIndex);
    }

    void FluidRenderer::upload(vk::raii::CommandBuffer &commandBuffer, const uint32_t slotIndex,
                               const RenderFrame &frame, const fluid::LiquidWorld *gpu) {
        Slot &slot = slots_[slotIndex % kSlots];
        slot.uploaded = false;
        slot.gpu = false;
        slot.spray = false;
        // A GPU liquid's drops are drawn from its own buffers; with any of
        // them in the frame the particle buffer is the solver's, and drops
        // from the CPU are not drawn that frame (one particle buffer a frame).
        const bool gpuLiquids = gpu != nullptr && gpu->hasParticles() &&
                                std::ranges::any_of(frame.fluids, [](const FluidDraw &fluid) { return fluid.run >= 0; });
        std::size_t total = 0;
        if (gpuLiquids) {
            // Spray alone still needs the passes (one placeholder drop: the
            // bulk's draw commands then draw none).
            total = std::max<std::size_t>(gpu->solver().particleBound(), gpu->solver().sprayBound() > 0 ? 1 : 0);
        } else {
            for (const FluidDraw &fluid : frame.fluids)
                if (fluid.run < 0)
                    total += fluid.particles.size();
        }
        if (total == 0)
            return;
        const vk::DeviceSize bytes = total * sizeof(FluidParticle);
        const vk::DeviceSize shapes = total * sizeof(FluidEllipsoid);
        if (slot.ellipsoids.size() < shapes) {
            // Grown by half again so a pouring liquid does not remake it every frame.
            const vk::DeviceSize capacity = std::max<vk::DeviceSize>(shapes + shapes / 2, 128 * 1024);
            slot.ellipsoids = compute::Buffer{device_, capacity, compute::Memory::Device};
        }
        if (!gpuLiquids && slot.particles.size() < bytes)
            slot.particles = compute::Buffer{device_, std::max<vk::DeviceSize>(bytes + bytes / 2, 64 * 1024),
                                             compute::Memory::Shared};
        if (!slot.anisotropy)
            slot.anisotropy = std::make_unique<FluidAnisotropy>(*compute_);
        std::vector<FluidAnisotropy::Liquid> liquids;
        liquids.reserve(frame.fluids.size());
        vk::Buffer particleBuffer{};
        if (gpuLiquids) {
            const fluid::MpmSolver &solver = gpu->solver();
            for (const FluidDraw &fluid : frame.fluids) {
                if (fluid.run < 0)
                    continue;
                liquids.push_back(FluidAnisotropy::Liquid{
                    .radius = std::max(fluid.radius, 1.0e-4f), .shutter = std::max(fluid.stretch, 0.0f),
                    .maxStretch = std::clamp(fluid.maxStretch, 1.0f, kMaxStretch),
                    .run = static_cast<uint32_t>(fluid.run), .radiusScale = std::max(fluid.radiusScale, 0.01f),
                });
            }
            const compute::BufferRange runs{solver.drawCommands(), 0, solver.drawCommands().size()};
            slot.anisotropy->record(*commandBuffer, compute::BufferRange{solver.renderParticles(), 0, bytes},
                                    compute::BufferRange{slot.ellipsoids, 0, shapes}, total, liquids, &runs);
            particleBuffer = solver.renderParticles().handle();
            slot.draws = solver.drawCommands().handle();
            slot.gpu = true;
            if (const auto bounds = gpu->bounds())
                slot.gpuBounds = *bounds;
            else
                slot.gpu = false;
            if (slot.gpu && solver.sprayBound() > 0) {
                if (!*slot.spraySet) {
                    const vk::DescriptorSetLayout handle = *particleLayout_;
                    auto sets = device_.getDevice().allocateDescriptorSets(vk::DescriptorSetAllocateInfo{
                        .descriptorPool = *pool_, .descriptorSetCount = 1, .pSetLayouts = &handle,
                    });
                    slot.spraySet = std::move(sets.front());
                }
                // Binding 1 (ellipsoids) is not read by the spray pass.
                const vk::DescriptorBufferInfo droplets{.buffer = solver.sprayParticles().handle(), .offset = 0,
                                                        .range = solver.sprayParticles().size()};
                const std::array infos{droplets, droplets};
                const vk::WriteDescriptorSet write{.dstSet = *slot.spraySet, .dstBinding = 0,
                                                   .descriptorCount = static_cast<uint32_t>(infos.size()),
                                                   .descriptorType = vk::DescriptorType::eStorageBuffer,
                                                   .pBufferInfo = infos.data()};
                device_.getDevice().updateDescriptorSets(write, {});
                slot.spray = true;
            }
        } else {
            auto *out = static_cast<std::byte *>(slot.particles.mapped());
            uint32_t first = 0;
            for (const FluidDraw &fluid : frame.fluids) {
                if (fluid.run >= 0)
                    continue;
                std::memcpy(out, fluid.particles.data(), fluid.particles.size_bytes());
                out += fluid.particles.size_bytes();
                const auto count = static_cast<uint32_t>(fluid.particles.size());
                float radius = 0.0f;
                for (const FluidParticle &particle : fluid.particles)
                    radius += particle.positionRadius.w;
                liquids.push_back(FluidAnisotropy::Liquid{
                    .first = first, .count = count, .radius = count > 0 ? radius / static_cast<float>(count) : 0.0f,
                    .shutter = std::max(fluid.stretch, 0.0f), .maxStretch = std::clamp(fluid.maxStretch, 1.0f, kMaxStretch),
                });
                first += count;
            }
            slot.anisotropy->record(*commandBuffer, compute::BufferRange{slot.particles, 0, bytes},
                                    compute::BufferRange{slot.ellipsoids, 0, shapes}, total, liquids);
            particleBuffer = slot.particles.handle();
        }
        if (!*slot.particleSet) {
            const vk::DescriptorSetLayout handle = *particleLayout_;
            auto sets = device_.getDevice().allocateDescriptorSets(vk::DescriptorSetAllocateInfo{
                .descriptorPool = *pool_, .descriptorSetCount = 1, .pSetLayouts = &handle,
            });
            slot.particleSet = std::move(sets.front());
        }
        // Written once a frame, before any pass binds it.
        const std::array infos{
            vk::DescriptorBufferInfo{.buffer = particleBuffer, .offset = 0, .range = bytes},
            vk::DescriptorBufferInfo{.buffer = slot.ellipsoids.handle(), .offset = 0, .range = shapes},
        };
        const vk::WriteDescriptorSet write{.dstSet = *slot.particleSet, .dstBinding = 0,
                                           .descriptorCount = static_cast<uint32_t>(infos.size()),
                                           .descriptorType = vk::DescriptorType::eStorageBuffer,
                                           .pBufferInfo = infos.data()};
        device_.getDevice().updateDescriptorSets(write, {});
        slot.uploaded = true;
    }

    bool FluidRenderer::drawn(const Slot &slot, const FluidDraw &fluid) {
        return fluid.run >= 0 ? slot.gpu : (!slot.gpu && !fluid.particles.empty());
    }

    void FluidRenderer::drawDrops(vk::raii::CommandBuffer &commandBuffer, const Slot &slot, const FluidDraw &fluid,
                                  const uint32_t first) {
        if (fluid.run >= 0)
            commandBuffer.drawIndirect(slot.draws, static_cast<vk::DeviceSize>(fluid.run) * 16u, 1, 16);
        else
            commandBuffer.draw(6, static_cast<uint32_t>(fluid.particles.size()), 0, first);
    }

    void FluidRenderer::recordShadows(vk::raii::CommandBuffer &commandBuffer, const uint32_t slotIndex,
                                      const RenderFrame &frame, const vk::DescriptorSet frameSet,
                                      const glm::mat4 &cascadeViewProj, const glm::vec3 towardLight) {
        const Slot &slot = slots_[slotIndex % kSlots];
        if (!slot.uploaded || !std::ranges::any_of(frame.fluids, [&slot](const FluidDraw &fluid) {
                return fluid.castShadows && drawn(slot, fluid);
            }))
            return;
        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *shadowPipeline_);
        const std::array sets{frameSet, *slot.particleSet};
        commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *shadowLayout_, 0, sets, {});
        const ShadowConstants constants{.viewProj = cascadeViewProj, .towardLight = glm::vec4{towardLight, 1.0f}};
        commandBuffer.pushConstants<ShadowConstants>(*shadowLayout_, vk::ShaderStageFlagBits::eVertex, 0, constants);
        uint32_t first = 0;
        for (const FluidDraw &fluid : frame.fluids) {
            if (fluid.castShadows && drawn(slot, fluid))
                drawDrops(commandBuffer, slot, fluid, first);
            if (fluid.run < 0)
                first += static_cast<uint32_t>(fluid.particles.size());
        }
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

    void FluidRenderer::recordSurface(vk::raii::CommandBuffer &commandBuffer, const uint32_t slotIndex,
                                      const RenderFrame &frame, const vk::Image sceneImage, const vk::Extent2D extent,
                                      const vk::ImageView sceneView, const vk::ImageView depthView,
                                      const vk::DescriptorSet frameSet, const vk::ImageView skyMap,
                                      const vk::Sampler skySampler, const fluid::LiquidWorld *gpu) {
        // A new frame for this slot: its sets are written afresh once.
        slots_[slotIndex % kSlots].prepared = false;
        slots_[slotIndex % kSlots].segmentsUploaded = false;
        if (extent.width == 0 || extent.height == 0)
            return;
        // The surface layer as last stepped: which liquids it holds, where.
        const fluid::SurfaceLayer *layer = gpu != nullptr ? &gpu->surface() : nullptr;
        const fluid::SurfaceReport *report =
            layer != nullptr && layer->latest() && layer->latest()->hasBounds ? &*layer->latest() : nullptr;
        const auto pooled = [&](const FluidDraw &fluid) {
            if (report == nullptr || fluid.run < 0 || fluid.run >= 15)
                return false;
            const auto m = static_cast<std::size_t>(fluid.run);
            return report->volume[m] > 0.0 || report->residue[m] > 0.0 || report->dampCells > 0;
        };
        std::size_t total = 0;
        std::size_t trails = 0;
        std::size_t trailAt = 0; // the first trail in the segments buffer, past every thread
        bool anyPool = false;
        for (const FluidDraw &fluid : frame.fluids) {
            total += fluid.stains.size();
            trails += fluid.trails.size();
            trailAt += fluid.threads.size();
            anyPool = anyPool || pooled(fluid);
        }
        if (total == 0 && trails == 0 && !anyPool)
            return;
        Slot &slot = prepare(slotIndex, extent, depthView, skyMap, skySampler);
        uploadSegments(slot, frame);
        if (total > 0) {
            reserve(slot.stains, total * sizeof(FluidStain), vk::BufferUsageFlagBits::eVertexBuffer);
            auto *bytes = static_cast<std::byte *>(slot.stains.mapped);
            std::size_t offset = 0;
            for (const FluidDraw &fluid : frame.fluids) {
                if (!fluid.stains.empty())
                    std::memcpy(bytes + offset, fluid.stains.data(), fluid.stains.size_bytes());
                offset += fluid.stains.size_bytes();
            }
        }
        PoolConstants poolShared;
        if (anyPool) {
            const vk::DescriptorBufferInfo cells{layer->cells().handle(), 0, vk::WholeSize};
            device_.getDevice().updateDescriptorSets(
                vk::WriteDescriptorSet{.dstSet = *slot.surfaceSet, .dstBinding = 0, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &cells},
                {});
            for (uint32_t l = 0; l < fluid::SurfaceLayer::kLevels; ++l) {
                const fluid::SurfaceLayer::Placement &p = layer->placements()[l];
                poolShared.level[l] = glm::vec4{p.origin, p.cellSize, static_cast<float>(p.size)};
                poolShared.first[static_cast<int>(l)] = p.first;
            }
            poolShared.params = {1.0f / static_cast<float>(extent.width), 1.0f / static_cast<float>(extent.height),
                                 0.0f, 0.0f};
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
        bool dampTaken = false;
        for (const FluidDraw &fluid : frame.fluids) {
            const auto count = static_cast<uint32_t>(fluid.stains.size());
            const vk::DeviceSize thisOffset = stainOffset;
            stainOffset += fluid.stains.size_bytes();
            const auto trailCount = static_cast<uint32_t>(fluid.trails.size());
            const auto trailFirst = static_cast<uint32_t>(trailAt);
            trailAt += fluid.trails.size();
            const bool pool = pooled(fluid);
            if (count == 0 && trailCount == 0 && !pool)
                continue;
            // The screen it can reach: its runs' boxes, sized as the vertex
            // shader sizes them (fluid_stain.vert), and the layer's wet
            // area (the report is a frame or two old: grown by how far a
            // pool can have run since).
            ScreenCoverage coverage{viewProjection};
            for (const FluidStain &stain : fluid.stains) {
                const float radius = stain.positionRadius.w;
                const float splash = stain.params.w;
                const float ahead = radius * std::max(stain.alongElongation.w, 1.0f) * (2.4f + 4.6f * splash);
                const float side = radius * (2.4f + 1.2f * splash);
                const float reach = std::sqrt(ahead * ahead + side * side) + stain.params.z + 0.03f + radius * 0.15f;
                coverage.add(glm::vec3{stain.positionRadius}, reach);
            }
            for (const FluidSegment &trail : fluid.trails)
                coverage.add(0.5f * glm::vec3{trail.a + trail.b},
                             0.5f * glm::distance(glm::vec3{trail.a}, glm::vec3{trail.b}) + 2.0f * std::max(trail.a.w, trail.b.w) + 0.002f);
            if (pool) {
                // Up and down as far from a cell's bed as fluid_pool.frag still
                // takes a surface for it: on a slope that is most of a cell.
                const float slope = 0.02f + 0.75f * layer->placements()[fluid::SurfaceLayer::kLevels - 1].cellSize;
                const glm::vec3 around{0.3f, std::max(slope, 0.05f), 0.3f};
                const glm::vec3 lo = report->boundsMin - around;
                const glm::vec3 hi = report->boundsMax + around;
                coverage.addBox(lo, hi);
            }
            const std::optional<vk::Rect2D> onScreen = coverage.rect(extent);
            if (!onScreen)
                continue;
            // A pixel's neighbours are read for the film's slope.
            const vk::Rect2D area = grown(*onScreen, 2, 2, extent);

            // 1. The film: the layer's pools, then the wall runs.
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
                if (pool) {
                    PoolConstants constants = poolShared;
                    constants.first.w = static_cast<uint32_t>(fluid.run);
                    constants.params.z = std::max(fluid.surfaceFilm, 1.0e-5f);
                    constants.shape.x = std::max(fluid.surfacePool, 1.0e-4f);
                    // Damp cells no liquid owns any more are darkened once.
                    constants.params.w = dampTaken ? 0.0f : 1.0f;
                    dampTaken = true;
                    commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *poolPipeline_);
                    const std::array sets{frameSet, *slot.sceneDepthSet, *slot.surfaceSet};
                    commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *poolLayout_, 0, sets, {});
                    commandBuffer.pushConstants<PoolConstants>(*poolLayout_, vk::ShaderStageFlagBits::eFragment, 0,
                                                               constants);
                    commandBuffer.draw(3, 1, 0, 0);
                }
                if (count > 0) {
                    commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *stainPipeline_);
                    const std::array sets{frameSet, *slot.sceneDepthSet};
                    commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *stainLayout_, 0, sets, {});
                    commandBuffer.pushConstants<StainConstants>(*stainLayout_, vk::ShaderStageFlagBits::eFragment, 0,
                                                                stainConstants);
                    const vk::DeviceSize offsets[]{thisOffset};
                    commandBuffer.bindVertexBuffers(0, *slot.stains.buffer, offsets);
                    commandBuffer.draw(36, count, 0, 0);
                }
                if (trailCount > 0) {
                    commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *trailPipeline_);
                    const std::array sets{frameSet, *slot.sceneDepthSet};
                    commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *stainLayout_, 0, sets, {});
                    commandBuffer.pushConstants<StainConstants>(*stainLayout_, vk::ShaderStageFlagBits::eFragment, 0,
                                                                stainConstants);
                    commandBuffer.bindVertexBuffers(0, *slot.segments.buffer, vk::DeviceSize{0});
                    commandBuffer.draw(36, trailCount, 0, trailFirst);
                }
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
                               const vk::ImageView sceneView, const vk::Image depthImage,
                               const vk::ImageView depthView, const vk::DescriptorSet frameSet,
                               const vk::ImageView skyMap, const vk::Sampler skySampler) {
        // The last of the frame's passes: the slot's sets are written afresh
        // next frame, whatever was drawn before (or not) this one.
        struct Done {
            Slot &slot;
            ~Done() { slot.prepared = false; }
        } done{slots_[slotIndex % kSlots]};
        const bool threads = std::ranges::any_of(frame.fluids, [](const FluidDraw &fluid) { return !fluid.threads.empty() || !fluid.sheets.empty(); });
        if ((!done.slot.uploaded && !threads) || extent.width == 0 || extent.height == 0)
            return;
        Slot &slot = prepare(slotIndex, extent, depthView, skyMap, skySampler);
        uploadSegments(slot, frame);

        const glm::mat4 &view = frame.camera.view;
        const glm::mat4 &projection = frame.camera.projection;
        const glm::mat4 viewProjection = projection * view;
        // Pixels per metre at one metre away (screen height / 2 * P11).
        const float pixelsPerMetre = projection[1][1] * static_cast<float>(extent.height) * 0.5f;
        const glm::vec2 texel{1.0f / static_cast<float>(extent.width), 1.0f / static_cast<float>(extent.height)};
        const vk::Rect2D whole{{0, 0}, extent};
        constexpr auto colorOut = vk::PipelineStageFlagBits::eColorAttachmentOutput;
        constexpr auto fragment = vk::PipelineStageFlagBits::eFragmentShader;
        const auto toTarget = [&](const Image &image) {
            barrier(commandBuffer, *image.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal,
                    fragment, vk::AccessFlagBits::eShaderRead, colorOut, vk::AccessFlagBits::eColorAttachmentWrite);
        };
        const auto toRead = [&](const Image &image) {
            barrier(commandBuffer, *image.image, vk::ImageLayout::eColorAttachmentOptimal,
                    vk::ImageLayout::eShaderReadOnlyOptimal, colorOut, vk::AccessFlagBits::eColorAttachmentWrite,
                    fragment, vk::AccessFlagBits::eShaderRead);
        };

        // 0. The opaque scene's forward distance, once for every liquid.
        LiquidConstants opaque;
        opaque.narrow = {0.0f, 0.0f, projection[2][2], projection[3][2]};
        toTarget(slot.opaque);
        beginFullscreen(commandBuffer, *slot.opaque.view, extent, vk::AttachmentLoadOp::eDontCare, whole);
        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *opaquePipeline_);
        commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *fullscreenLayout_, 0, *slot.sceneDepthSet,
                                         {});
        commandBuffer.pushConstants<LiquidConstants>(*fullscreenLayout_, vk::ShaderStageFlagBits::eFragment, 0, opaque);
        commandBuffer.draw(3, 1, 0, 0);
        commandBuffer.endRendering();
        toRead(slot.opaque);

        constexpr auto both = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment;
        // What a liquid is and the part of the scene copied for it.
        const auto constantsOf = [&](const FluidDraw &fluid, const float radius, const vk::Rect2D &copyArea) {
            LiquidConstants constants;
            constants.absorption = glm::vec4{glm::max(fluid.absorption, glm::vec3{0.0f}),
                                             std::clamp(fluid.opacity, 0.0f, 1.0f)};
            constants.albedo = glm::vec4{fluid.albedo, std::clamp(fluid.roughness, 0.0f, 1.0f)};
            constants.surface = {std::clamp(fluid.ior, 1.0f, 3.0f), std::clamp(fluid.reflectance, 0.0f, 1.0f),
                                 std::max(fluid.scattering, 0.0f), radius};
            constants.screen = {texel.x, texel.y, pixelsPerMetre, kSmallDropPixels};
            constants.motion = {0.0f, 0.0f, 0.0f, radius * std::max(fluid.smoothing, 0.5f) * kFilterSigmaPerSmoothing};
            constants.narrow = {0.0f, 0.0f, radius * kFilterRangeRadii, radius * kFilterPullRadii};
            constants.copied = glm::vec4{
                (static_cast<float>(copyArea.offset.x) + 0.5f) * texel.x,
                (static_cast<float>(copyArea.offset.y) + 0.5f) * texel.y,
                (static_cast<float>(copyArea.offset.x + static_cast<int32_t>(copyArea.extent.width)) - 0.5f) * texel.x,
                (static_cast<float>(copyArea.offset.y + static_cast<int32_t>(copyArea.extent.height)) - 0.5f) * texel.y};
            return constants;
        };
        uint32_t first = 0;
        for (const FluidDraw &fluid : frame.fluids) {
            const uint32_t thisFirst = first;
            if (fluid.run < 0)
                first += static_cast<uint32_t>(fluid.particles.size());
            if (!slot.uploaded || !drawn(slot, fluid))
                continue;
            // How far a drop's ellipsoid can reach from it (fluid_anisotropy.comp):
            // the longest axis anisotropy gives (k_r^(2/3) radii, volume kept)
            // swept on by its motion blur, at most maxStretch radii.
            const float longest = std::clamp(fluid.maxStretch, 1.0f, kMaxStretch);
            const float anisotropic = std::pow(FluidAnisotropy::kMaxRatio, 2.0f / 3.0f) + 0.1f;
            const float shutter = std::max(fluid.stretch, 0.0f);
            ScreenCoverage coverage{viewProjection};
            float radius = 0.0f;
            if (fluid.run >= 0) {
                // A GPU liquid: the box its drops surely lie in (the solver's
                // bounds, grown by its motion since), each drop at most its
                // longest stretch beyond it.
                radius = std::max(fluid.radius, 1.0e-4f);
                const glm::vec3 reach{longest * radius * 1.5f};
                coverage.addBox(slot.gpuBounds.first - reach, slot.gpuBounds.second + reach);
            } else {
                for (const FluidParticle &particle : fluid.particles) {
                    const float r = particle.positionRadius.w;
                    radius += r;
                    const float swept = std::min(anisotropic * r + 0.5f * glm::length(glm::vec3{particle.velocity}) * shutter,
                                                 longest * r);
                    coverage.add(glm::vec3{particle.positionRadius}, std::max(anisotropic * r, swept));
                }
                radius /= static_cast<float>(fluid.particles.size());
            }
            // Only the part of the screen the liquid is on is worked on: its
            // drops (stretched at their longest), the filter's reach round
            // them, what refraction can bend in for the copy. A far drop is
            // drawn a pixel or so wide (fluid_particle.vert): two more.
            const auto found = coverage.rect(extent);
            if (!found)
                continue;
            const vk::Rect2D onScreen = grown(*found, 2, 2, extent);
            const vk::Rect2D filterArea = grown(onScreen, kFilterMargin, kFilterMargin, extent);
            const vk::Rect2D copyArea = grown(onScreen, kRefractionMargin, kRefractionMargin, extent);

            LiquidConstants constants = constantsOf(fluid, radius, copyArea);
            const std::array particleSets{frameSet, *slot.particleSet, *slot.opaqueSet};

            // 1 + 2. Depth (nearest front) of the drops big enough for the
            // surface, and thickness of every drop.
            toTarget(slot.distance);
            toTarget(slot.thickness);
            barrier(commandBuffer, *slot.depth.image, vk::ImageLayout::eUndefined,
                    vk::ImageLayout::eDepthStencilAttachmentOptimal, vk::PipelineStageFlagBits::eLateFragmentTests,
                    vk::AccessFlagBits::eDepthStencilAttachmentWrite, vk::PipelineStageFlagBits::eEarlyFragmentTests,
                    vk::AccessFlagBits::eDepthStencilAttachmentRead | vk::AccessFlagBits::eDepthStencilAttachmentWrite,
                    vk::ImageAspectFlagBits::eDepth);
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
                info.renderArea = filterArea;
                info.layerCount = 1;
                info.colorAttachmentCount = 1;
                info.pColorAttachments = &color;
                info.pDepthAttachment = &depth;
                commandBuffer.beginRendering(info);
                sceneViewport(commandBuffer, extent, filterArea);
                commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *depthPipeline_);
                commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *splatLayout_, 0, particleSets, {});
                constants.motion.z = 0.0f;
                commandBuffer.pushConstants<LiquidConstants>(*splatLayout_, both, 0, constants);
                drawDrops(commandBuffer, slot, fluid, thisFirst);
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
                info.renderArea = filterArea;
                info.layerCount = 1;
                info.colorAttachmentCount = 1;
                info.pColorAttachments = &color;
                commandBuffer.beginRendering(info);
                sceneViewport(commandBuffer, extent, filterArea);
                commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *thicknessPipeline_);
                commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *splatLayout_, 0, particleSets, {});
                constants.motion.z = 1.0f;
                commandBuffer.pushConstants<LiquidConstants>(*splatLayout_, both, 0, constants);
                drawDrops(commandBuffer, slot, fluid, thisFirst);
                commandBuffer.endRendering();
            }
            toRead(slot.distance);
            toRead(slot.thickness);

            // 3. The narrow-range filter: two iterations of a pass across
            // and one down, then the 2D clean-up; it ends in smoothA.
            struct FilterPass {
                const vk::raii::DescriptorSet *source;
                const Image *target;
                glm::vec2 step;
                float kind;
            };
            const std::array<FilterPass, 5> passes{
                FilterPass{&slot.distanceSet, &slot.smoothA, {1.0f, 0.0f}, 0.0f},
                FilterPass{&slot.smoothASet, &slot.smoothB, {0.0f, 1.0f}, 0.0f},
                FilterPass{&slot.smoothBSet, &slot.smoothA, {1.0f, 0.0f}, 0.0f},
                FilterPass{&slot.smoothASet, &slot.smoothB, {0.0f, 1.0f}, 0.0f},
                FilterPass{&slot.smoothBSet, &slot.smoothA, {0.0f, 0.0f}, 1.0f},
            };
            for (const FilterPass &pass : passes) {
                toTarget(*pass.target);
                beginFullscreen(commandBuffer, *pass.target->view, extent, vk::AttachmentLoadOp::eDontCare, filterArea);
                commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *filterPipeline_);
                commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *fullscreenLayout_, 0, **pass.source,
                                                 {});
                LiquidConstants filter = constants;
                filter.motion.z = pass.kind;
                filter.narrow.x = pass.step.x;
                filter.narrow.y = pass.step.y;
                commandBuffer.pushConstants<LiquidConstants>(*fullscreenLayout_, vk::ShaderStageFlagBits::eFragment, 0,
                                                             filter);
                commandBuffer.draw(3, 1, 0, 0);
                commandBuffer.endRendering();
                toRead(*pass.target);
            }

            // 4. The scene as it is (this liquid refracts what is behind,
            // earlier liquids included), then the surface and the small
            // drops over it, into the colour and the depth.
            copyScene(commandBuffer, sceneImage, *slot.copy.image, copyArea);
            depthBarrier(commandBuffer, depthImage, true);
            {
                vk::RenderingAttachmentInfo color;
                color.imageView = sceneView;
                color.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
                color.loadOp = vk::AttachmentLoadOp::eLoad;
                color.storeOp = vk::AttachmentStoreOp::eStore;
                vk::RenderingAttachmentInfo depth;
                depth.imageView = depthView;
                depth.imageLayout = vk::ImageLayout::eDepthStencilAttachmentOptimal;
                depth.loadOp = vk::AttachmentLoadOp::eLoad;
                depth.storeOp = vk::AttachmentStoreOp::eStore;
                vk::RenderingInfo info;
                info.renderArea = onScreen;
                info.layerCount = 1;
                info.colorAttachmentCount = 1;
                info.pColorAttachments = &color;
                info.pDepthAttachment = &depth;
                commandBuffer.beginRendering(info);
                const std::array sets{frameSet, *slot.particleSet, *slot.compositeSet};
                // The composite: a fullscreen triangle, top-left origin.
                commandBuffer.setViewport(0, vk::Viewport(0.0f, 0.0f, static_cast<float>(extent.width),
                                                          static_cast<float>(extent.height), 0.0f, 1.0f));
                commandBuffer.setScissor(0, onScreen);
                commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *compositePipeline_);
                commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *spriteLayout_, 0, sets, {});
                constants.motion.z = 0.0f;
                commandBuffer.pushConstants<LiquidConstants>(*spriteLayout_, both, 0, constants);
                commandBuffer.draw(3, 1, 0, 0);
                // The small drops, through the scene's own viewport.
                sceneViewport(commandBuffer, extent, onScreen);
                commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *spritePipeline_);
                constants.motion.z = 2.0f;
                commandBuffer.pushConstants<LiquidConstants>(*spriteLayout_, both, 0, constants);
                drawDrops(commandBuffer, slot, fluid, thisFirst);
                // 6. Its spray, over the surface it flies from or lands in.
                if (fluid.spray && fluid.run >= 0 && slot.spray) {
                    const std::array spraySets{frameSet, *slot.spraySet, *slot.compositeSet};
                    commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *sprayPipeline_);
                    commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *spriteLayout_, 0, spraySets,
                                                     {});
                    LiquidConstants spray = constants;
                    spray.motion = {shutter, longest, 3.0f, 0.0f};
                    // narrow.x: a frame count, so the mist's coverage
                    // threshold moves each frame and TAA averages it.
                    spray.narrow.x = static_cast<float>(sprayFrame_++ % 64u);
                    commandBuffer.pushConstants<LiquidConstants>(*spriteLayout_, both, 0, spray);
                    commandBuffer.drawIndirect(slot.draws,
                                               static_cast<vk::DeviceSize>(fluid::MpmSolver::kSprayDraws + fluid.run) *
                                                   16u,
                                               1, 16);
                }
                commandBuffer.endRendering();
            }
            depthBarrier(commandBuffer, depthImage, false);
        }
        // 7. Threads, over whatever liquid they fly from or fall into.
        uint32_t threadFirst = 0;
        uint32_t sheetFirst = 0;
        for (const FluidDraw &fluid : frame.fluids) {
            const uint32_t thisFirst = threadFirst;
            const auto count = static_cast<uint32_t>(fluid.threads.size());
            threadFirst += count;
            const uint32_t thisSheet = sheetFirst;
            const auto corners = static_cast<uint32_t>(fluid.sheets.size());
            sheetFirst += corners;
            if (count == 0 && corners == 0)
                continue;
            ScreenCoverage coverage{viewProjection};
            for (const FluidSegment &thread : fluid.threads)
                coverage.add(0.5f * glm::vec3{thread.a + thread.b},
                             0.5f * glm::distance(glm::vec3{thread.a}, glm::vec3{thread.b}) + 1.2f * std::max(thread.a.w, thread.b.w));
            for (const FluidSheetVertex &corner : fluid.sheets)
                coverage.add(glm::vec3{corner.position}, 0.004f);
            const auto found = coverage.rect(extent);
            if (!found)
                continue;
            const vk::Rect2D onScreen = grown(*found, 3, 3, extent);
            const vk::Rect2D copyArea = grown(onScreen, kRefractionMargin, kRefractionMargin, extent);
            copyScene(commandBuffer, sceneImage, *slot.copy.image, copyArea);
            depthBarrier(commandBuffer, depthImage, true);
            vk::RenderingAttachmentInfo color;
            color.imageView = sceneView;
            color.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
            color.loadOp = vk::AttachmentLoadOp::eLoad;
            color.storeOp = vk::AttachmentStoreOp::eStore;
            vk::RenderingAttachmentInfo depth;
            depth.imageView = depthView;
            depth.imageLayout = vk::ImageLayout::eDepthStencilAttachmentOptimal;
            depth.loadOp = vk::AttachmentLoadOp::eLoad;
            depth.storeOp = vk::AttachmentStoreOp::eStore;
            vk::RenderingInfo info;
            info.renderArea = onScreen;
            info.layerCount = 1;
            info.colorAttachmentCount = 1;
            info.pColorAttachments = &color;
            info.pDepthAttachment = &depth;
            commandBuffer.beginRendering(info);
            sceneViewport(commandBuffer, extent, onScreen);
            // (Set 1, the drops, is not read by a thread.)
            commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, corners > 0 ? *sheetPipeline_ : *threadPipeline_);
            commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *spriteLayout_, 0, frameSet, {});
            commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *spriteLayout_, 2, *slot.compositeSet, {});
            commandBuffer.pushConstants<LiquidConstants>(*spriteLayout_, both, 0, constantsOf(fluid, 0.0015f, copyArea));
            if (corners > 0) {
                commandBuffer.bindVertexBuffers(0, *slot.sheets.buffer, vk::DeviceSize{0});
                commandBuffer.draw(corners, 1, thisSheet, 0);
                commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *threadPipeline_);
            }
            if (count > 0) {
                commandBuffer.bindVertexBuffers(0, *slot.segments.buffer, vk::DeviceSize{0});
                commandBuffer.draw(6, count, 0, thisFirst);
            }
            commandBuffer.endRendering();
            depthBarrier(commandBuffer, depthImage, false);
        }
    }
}
