#include "render/gpu_rating.hxx"
#include "render/renderer.hxx"
#include "render/gpu_markers.hxx"
#include "platform/boot_timeline.hxx"
#include "util/logger.hxx"

#include <iostream>
#include <algorithm>
#include <iterator>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <utility>
#include <vector>

#include <glm/ext/matrix_clip_space.hpp>
#include <glm/ext/matrix_transform.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/packing.hpp>

#include "render/visual_assets.hxx"
#include "types/fragment_material_params.hxx"
#include "types/light.hxx"
#include "util/vulkan.hxx"

namespace york::render {
    namespace {
        // A tree's root drives every vertex of the crown. Evaluate the field
        // once when streaming the instance. Grass has resident (unchanging)
        // instances and evaluates the same field in wind.glsl.
        float windHash(glm::vec2 p) {
            return glm::fract(std::sin(glm::dot(p, glm::vec2{127.1f, 311.7f})) * 43758.5453f);
        }

        float windNoise(glm::vec2 p) {
            const auto i = glm::floor(p);
            const auto f = glm::smoothstep(glm::vec2{0}, glm::vec2{1}, glm::fract(p));
            return glm::mix(glm::mix(windHash(i), windHash(i + glm::vec2{1, 0}), f.x),
                            glm::mix(windHash(i + glm::vec2{0, 1}), windHash(i + glm::vec2{1, 1}), f.x), f.y);
        }

        glm::vec4 instanceWind(const glm::vec2 root, const glm::vec2 along, const float speed,
                               const SkySettings &sky, const InstanceBatch &batch) {
            if (speed < 1.0e-3f || (batch.windSway <= 0 && batch.flutter <= 0))
                return {};
            const auto p = root - along * (sky.time * std::max(speed, 1.0f) * 1.4f);
            const float waves = windNoise({glm::dot(p, along) * 0.11f,
                                           glm::dot(p, glm::vec2{-along.y, along.x}) * 0.035f});
            const float field = glm::smoothstep(0.25f, 1.15f, windNoise(p * 0.018f) * 0.55f + waves * 0.75f);
            const float gust = glm::mix(0.75f, 0.25f + 1.35f * field, std::clamp(sky.gustiness, 0.0f, 1.0f));
            const float phase = windHash(root) * 6.2831853f;
            const float angle = sky.time * 6.2831853f * (batch.swayFrequency > 0 ? batch.swayFrequency : 0.35f);
            const float rock = std::sin(angle + phase) * 0.35f + std::sin(angle * 2.3f + phase * 1.7f) * 0.12f;
            return {gust, phase, rock, 0.0f};
        }

        // Opt-in per-stage frame timing (YORK_FRAME_TIMING=1). It splits the
        // render frame into the parts that block on the GPU (the slot fence,
        // the image acquire, the present) and the parts that are pure CPU
        // cost (uploading this frame's instances and recording the command
        // buffer). A long fence/acquire wait means the GPU is the limiter; a
        // short wait next to a fat upload/record means the CPU is, and the GPU
        // is starving. Averages print to stderr once a second.
        class FrameProfiler {
        public:
            static FrameProfiler &instance() {
                static FrameProfiler profiler;
                return profiler;
            }

            [[nodiscard]] bool enabled() const { return enabled_; }

            void record(double waitMs, double acquireMs, double uploadMs, double recordMs, double presentMs,
                        double totalMs) {
                // Beside the engine's own line for the same frame.
                static const double spikeMs = [] {
                    const char *value = std::getenv("YORK_FRAME_SPIKES");
                    return value != nullptr ? std::strtod(value, nullptr) : 0.0;
                }();
                if (spikeMs > 0.0 && totalMs > spikeMs)
                    std::cerr << "[spike] renderer " << totalMs << " ms | fence " << waitMs << " acquire " << acquireMs
                              << " upload " << uploadMs << " record " << recordMs << " submit+present " << presentMs << '\n';
                wait_ += waitMs;
                acquire_ += acquireMs;
                upload_ += uploadMs;
                record_ += recordMs;
                present_ += presentMs;
                total_ += totalMs;
                ++frames_;
                const auto now = std::chrono::steady_clock::now();
                if (now - lastReport_ < std::chrono::seconds{1})
                    return;
                const double n = static_cast<double>(frames_);
                std::fprintf(stderr,
                    "[frame] %.1f fps | %.2f ms/frame  gpuWait(fence %.2f + acquire %.2f + present %.2f) "
                    "cpu(upload %.2f + record %.2f)\n",
                    n / std::chrono::duration<double>(now - lastReport_).count(), total_ / n, wait_ / n,
                    acquire_ / n, present_ / n, upload_ / n, record_ / n);
                wait_ = acquire_ = upload_ = record_ = present_ = total_ = 0.0;
                frames_ = 0;
                lastReport_ = now;
            }

        private:
            FrameProfiler() : enabled_{std::getenv("YORK_FRAME_TIMING") != nullptr} {}

            bool enabled_;
            std::chrono::steady_clock::time_point lastReport_{std::chrono::steady_clock::now()};
            double wait_{}, acquire_{}, upload_{}, record_{}, present_{}, total_{};
            std::uint64_t frames_{};
        };

        // Whether a world-space sphere (xyz centre, w radius) can touch the
        // clip volume of `viewProjection` (Vulkan: -w <= x,y <= w, 0 <= z <= w).
        // Conservative: the radius is projected along each clip axis.
        bool sphereInClip(const glm::mat4 &viewProjection, const glm::vec4 sphere) {
            const glm::vec4 clip = viewProjection * glm::vec4{glm::vec3{sphere}, 1.0f};
            glm::vec4 radius{};
            for (int axis = 0; axis < 4; ++axis)
                radius[axis] = sphere.w * (std::abs(viewProjection[0][axis]) + std::abs(viewProjection[1][axis]) +
                                           std::abs(viewProjection[2][axis]));
            return !(clip.x + radius.x < -clip.w - radius.w || clip.x - radius.x > clip.w + radius.w ||
                     clip.y + radius.y < -clip.w - radius.w || clip.y - radius.y > clip.w + radius.w ||
                     clip.z + radius.z < 0.0f || clip.z - radius.z > clip.w + radius.w);
        }

        // Triangles submitted per frame by kind (YORK_FRAME_TIMING), to tell
        // a geometry-bound pass from a fill-bound one.
        struct TriangleCounts {
            std::uint64_t scene{}, trees{}, grass{}, shadow{}, kept{}, frames{};
        };
        TriangleCounts gTriangles;

        // GPU-side per-pass timing, printed alongside FrameProfiler.
        class GpuPassProfiler {
        public:
            static GpuPassProfiler &instance() {
                static GpuPassProfiler profiler;
                return profiler;
            }

            void record(double preparation, double shadow, double sky, double opaque, double fog, double post, double effects) {
                preparation_ += preparation;
                shadow_ += shadow;
                sky_ += sky;
                opaque_ += opaque;
                fog_ += fog;
                post_ += post;
                effects_ += effects;
                ++frames_;
                const auto now = std::chrono::steady_clock::now();
                if (now - lastReport_ < std::chrono::seconds{1})
                    return;
                const double n = static_cast<double>(frames_);
                std::fprintf(stderr,
                    "[frame] gpu %.2f ms  prep(stains/liquid) %.2f | shadow %.2f | sky+clouds %.2f | opaque(grass/trees) %.2f | "
                    "fog+ao %.2f | post(bloom/dof/mblur) %.2f | effects+ui %.2f\n",
                    (preparation_ + shadow_ + sky_ + opaque_ + fog_ + post_ + effects_) / n,
                    preparation_ / n, shadow_ / n, sky_ / n, opaque_ / n,
                    fog_ / n, post_ / n, effects_ / n);
                if (gTriangles.frames > 0) {
                    const double f = static_cast<double>(gTriangles.frames) * 1000.0;
                    std::fprintf(stderr, "[frame] ktris/frame scene(terrain+parts) %.0f | trees %.0f | grass %.0f | shadow %.0f | shadow kept %.0f\n",
                                 gTriangles.scene / f, gTriangles.trees / f, gTriangles.grass / f, gTriangles.shadow / f, gTriangles.kept / f);
                    gTriangles = {};
                }
                preparation_ = shadow_ = sky_ = opaque_ = fog_ = post_ = effects_ = 0.0;
                frames_ = 0;
                lastReport_ = now;
            }

        private:
            std::chrono::steady_clock::time_point lastReport_{std::chrono::steady_clock::now()};
            double preparation_{}, shadow_{}, sky_{}, opaque_{}, fog_{}, post_{}, effects_{};
            std::uint64_t frames_{};
        };
    }

    Renderer::Renderer(Device &device, Swapchain &swapchain,
        const RenderPipeline &pipeline, types::UniformRegistry &uniformRegistry)
        : device_{device}, swapchain_{swapchain}, pipeline_{pipeline},
        uniformRegistry_{uniformRegistry} {}

    Renderer::~Renderer() {
        // A failed device initialization must not turn into a crash during
        // exception unwinding; the null device has nothing to wait for.
        device_.drain();
        if (gpuTimingEnabled_)
            gpu_markers::destroy();
    }

    namespace {
        // The atlas a primitive's stains are in: one per surface and material.
        uint64_t stainKey(const uint64_t surface, const types::MeshPrimitiveData &primitive) {
            return surface | static_cast<uint64_t>((primitive.materialIndex.value_or(0xfffeu) + 1u) & 0xffffu) << 48;
        }
    }

    void Renderer::initialize() {
        namespace boot = platform::boot;
        createShadowResources();
        boot::mark("  passes: shadow map");
        // Before the frame sets are written: they bind its sky map.
        static_assert(Atmosphere::kSlots >= maxFramesInFlight);
        atmosphere_ = std::make_unique<Atmosphere>(device_, pipeline_);
        atmosphere_->setFogDivisor(lite_ ? 4 : 2);
        boot::mark("  passes: atmosphere");
        static_assert(PostProcess::kSlots >= maxFramesInFlight);
        postProcess_ = std::make_unique<PostProcess>(device_, pipeline_);
        boot::mark("  passes: post-process");
        fluidRenderer_ = std::make_unique<FluidRenderer>(device_, pipeline_);
        boot::mark("  passes: fluid renderer");
        particleRenderer_ = std::make_unique<ParticleRenderer>(device_, pipeline_);
        static_assert(StainAtlases::kSlots >= maxFramesInFlight);
        stainAtlases_ = std::make_unique<StainAtlases>(
            device_, [this](const std::string_view name) { return pipeline_.shaderModule(name); });
        boot::mark("  passes: stain atlases");
        static_assert(WoundAtlases::kSlots >= maxFramesInFlight);
        woundAtlases_ = std::make_unique<WoundAtlases>(
            device_, [this](const std::string_view name) { return pipeline_.shaderModule(name); });
        boot::mark("  passes: wound atlases");
        static_assert(ScreenEffects::kSlots >= maxFramesInFlight);
        screenEffects_ = std::make_unique<ScreenEffects>(device_, pipeline_);
        boot::mark("  passes: screen effects");
        static_assert(UiOverlay::kSlots >= maxFramesInFlight);
        uiOverlay_ = std::make_unique<UiOverlay>(device_, pipeline_);
        boot::mark("  passes: ui overlay");
        createUniformResources();
        createCommandPool();
        createDepthResources();
        createCommandBuffers();
        createSyncObjects();
        createRenderFinishedSemaphores();
        createGpuTimestamps();
        boot::mark("  passes: frame resources");
    }

    void Renderer::createGpuTimestamps() {
        gpuTimingEnabled_ = std::getenv("YORK_FRAME_TIMING") != nullptr;
#if defined(__APPLE__)
        // A tile GPU pays for every stamp, and nothing here has needed the time.
        if (!gpuTimingEnabled_)
            return;
#endif
        const auto limits = device_.getPhysicalDevice().getProperties().limits;
        // A device that cannot timestamp (period 0) just skips GPU timing; the
        // CPU-side FrameProfiler still reports.
        if (limits.timestampPeriod <= 0.0f) {
            LOG_WARN("GPU timestamps unavailable on this device; skipping per-pass timing");
            gpuTimingEnabled_ = false;
            return;
        }
        gpuStamps_ = true;
        timestampPeriodNs_ = limits.timestampPeriod;
        vk::QueryPoolCreateInfo info;
        info.queryType = vk::QueryType::eTimestamp;
        info.queryCount = kGpuStages * maxFramesInFlight;
        timestampPool_ = vk::raii::QueryPool{device_.getDevice(), info};
        if (gpuTimingEnabled_)
            gpu_markers::create(device_.getDevice(), timestampPeriodNs_, maxFramesInFlight);
    }

    void Renderer::writeGpuStage(vk::raii::CommandBuffer &commandBuffer, const uint32_t frameIndex,
                                 const GpuStage stage) {
        // Only the whole frame is timed unless someone asked for its parts.
        if (!gpuStamps_ || (!gpuTimingEnabled_ && stage != Begin && stage != End))
            return;
        // Begin marks the top of the frame; every later boundary marks the
        // point where all prior passes have drained, so consecutive deltas are
        // per-pass GPU time.
        commandBuffer.writeTimestamp(stage == Begin ? vk::PipelineStageFlagBits::eTopOfPipe
                                                    : vk::PipelineStageFlagBits::eBottomOfPipe,
                                     *timestampPool_, frameIndex * kGpuStages + stage);
    }

    void Renderer::readGpuTimestamps(const uint32_t frameIndex) {
        gpuFrameMs_ = 0.0;
        if (!gpuStamps_ || !gpuStageWritten_[frameIndex])
            return;
        const uint32_t base = frameIndex * kGpuStages;
        const auto stamp = [&](const GpuStage stage) {
            const auto [result, value] = timestampPool_.getResult<std::uint64_t>(
                base + stage, 1, sizeof(std::uint64_t), vk::QueryResultFlagBits::e64);
            return result == vk::Result::eSuccess ? value : std::uint64_t{0};
        };
        const std::uint64_t began = stamp(Begin), ended = stamp(End);
        if (began != 0 && ended > began)
            gpuFrameMs_ = static_cast<double>(ended - began) * timestampPeriodNs_ * 1.0e-6;
        if (!gpuTimingEnabled_)
            return;
        const auto [result, stamps] = timestampPool_.getResults<std::uint64_t>(
            base, kGpuStages, kGpuStages * sizeof(std::uint64_t), sizeof(std::uint64_t), vk::QueryResultFlagBits::e64);
        if (result != vk::Result::eSuccess)
            return; // not ready yet (e.g. the slot's first few frames)
        const double toMs = timestampPeriodNs_ * 1.0e-6;
        const auto span = [&](const GpuStage from, const GpuStage to) {
            return stamps[to] >= stamps[from] ? static_cast<double>(stamps[to] - stamps[from]) * toMs : 0.0;
        };
        GpuPassProfiler::instance().record(span(Begin, AfterPreparation), span(AfterPreparation, AfterShadow),
                                           span(AfterShadow, AfterSky),
                                           span(AfterSky, AfterOpaque), span(AfterOpaque, AfterFog),
                                           span(AfterFog, AfterPost), span(AfterPost, End));
    }

    void Renderer::createShadowResources() {
        // The shadow map never resizes with the swapchain; it hangs off the
        // pipeline's depth format.
        shadowMap_ = std::make_unique<ShadowMap>(device_, pipeline_.getDepthFormat(), shadowMapSize_);
    }

    void Renderer::setShadowMapSize(const uint32_t size) {
        if (size == shadowMapSize_)
            return;
        shadowMapSize_ = size;
        if (!shadowMap_)
            return;   // before initialize(): createShadowResources reads it
        device_.getDevice().waitIdle();
        shadowMap_ = std::make_unique<ShadowMap>(device_, pipeline_.getDepthFormat(), shadowMapSize_);
        // The sets sampled the old atlas; the new one starts undefined and
        // every cascade has to be drawn into it before it is read.
        const vk::DescriptorImageInfo shadowInfo{
            .sampler = *shadowMap_->sampler(),
            .imageView = shadowMap_->view(),
            .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        };
        for (const auto &set : descriptorSets_) {
            device_.getDevice().updateDescriptorSets(vk::WriteDescriptorSet{
                .dstSet = *set, .dstBinding = 1, .dstArrayElement = 0, .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &shadowInfo}, {});
        }
        shadowReadLayoutValid_ = false;
        for (CascadeCache &cache : cascadeCache_)
            cache.valid = false;
        cascadeDue_.fill(true);
    }

    void Renderer::setLite(const bool lite) {
        lite_ = lite;
        if (atmosphere_)
            atmosphere_->setFogDivisor(lite ? 4 : 2);
    }

    void Renderer::setLampShadowSize(const uint32_t size) {
        if (size == lampAtlasSize_ || size == 0)
            return;
        lampAtlasSize_ = size;
        if (!lampLive_)
            return;   // before initialize()
        device_.getDevice().waitIdle();
        createLampShadowResources();
        const vk::DescriptorImageInfo lampInfo{
            .sampler = *lampLive_->sampler(), .imageView = lampLive_->view(),
            .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal};
        for (const auto &set : descriptorSets_)
            device_.getDevice().updateDescriptorSets(vk::WriteDescriptorSet{
                .dstSet = *set, .dstBinding = 4, .dstArrayElement = 0, .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &lampInfo}, {});
    }

    vk::Extent2D Renderer::sceneExtentFor(const vk::Extent2D outputExtent) const {
        if (renderScale_ >= 0.999f || outputExtent.width == 0 || outputExtent.height == 0)
            return outputExtent;
        return vk::Extent2D{
            std::max(1u, static_cast<uint32_t>(std::lround(outputExtent.width * renderScale_))),
            std::max(1u, static_cast<uint32_t>(std::lround(outputExtent.height * renderScale_)))};
    }

    void Renderer::setRenderScale(float scale) {
        // An explicit env override wins, so the scale can be tuned against a
        // built binary without a rebuild.
        if (const char *env = std::getenv("YORK_RENDER_SCALE")) {
            try { scale = std::stof(env); } catch (...) {}
        }
        scale = std::clamp(scale, 0.25f, 1.0f);
        if (scale == renderScale_)
            return;
        renderScale_ = scale;
        // The window depth buffer is sized to the scene extent; resize it now
        // if the device is already up (setRenderScale may also be called before
        // initialize(), where createDepthResources runs later anyway).
        if (device_.isInitialized() && swapchain_.getExtent().width > 0) {
            device_.getDevice().waitIdle();
            createDepthResources();
            if (postProcess_) postProcess_->invalidateDepth();
            if (atmosphere_) atmosphere_->invalidateDepth();
        }
    }

    void Renderer::createDepthResources() {
        if (swapchain_.getExtent().width == 0 || swapchain_.getExtent().height == 0) {
            // A minimized window has nothing worth rendering into; drawFrame
            // still finds a null depth buffer if it ever runs against an
            // empty extent, which also means no attachments were used.
            depthBuffer_.reset();
            return;
        }
        // Scaled by renderScale_: the window path renders the scene (and so its
        // depth) at a lower resolution than the swapchain and upscales in the
        // tonemap.
        depthBuffer_ = std::make_unique<DepthBuffer>(
            device_, sceneExtentFor(swapchain_.getExtent()), pipeline_.getDepthFormat());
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
            // bindings 1-5 of set 0: shadow, sky, liquid stain and lamp shadow map and probes, per frame slot.
            vk::DescriptorPoolSize{
                .type = vk::DescriptorType::eCombinedImageSampler,
                .descriptorCount = 5 * maxFramesInFlight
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

        // binding 5: the light probes, a single dark one until some arrive.
        createProbeTexture({1, 1, 1});

        // binding 4: the lamps' shadow atlas (fixed size, never reallocated).
        createLampShadowResources();
        const vk::DescriptorImageInfo lampInfo{
            .sampler = *lampLive_->sampler(),
            .imageView = lampLive_->view(),
            .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        };
        for (const auto &set : descriptorSets_)
            device_.getDevice().updateDescriptorSets(vk::WriteDescriptorSet{
                .dstSet = *set, .dstBinding = 4, .dstArrayElement = 0, .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &lampInfo}, {});

        // binding 3: this slot's liquid stain map (fixed size, never reallocated).
        createStainMapResources();
        for (uint32_t frame = 0; frame < maxFramesInFlight; ++frame) {
            const vk::DescriptorImageInfo puddleInfo{
                .sampler = *stainMapSampler_,
                .imageView = *stainMapSlots_[frame].view,
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            };
            const vk::WriteDescriptorSet write{
                .dstSet = *descriptorSets_[frame],
                .dstBinding = 3,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                .pImageInfo = &puddleInfo,
            };
            device_.getDevice().updateDescriptorSets(write, {});
        }

        // binding 2: the sky map, which also never reallocates.
        const vk::DescriptorImageInfo skyInfo{
            .sampler = atmosphere_->skyMapSampler(),
            .imageView = atmosphere_->skyMapView(),
            .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        };
        for (uint32_t frame = 0; frame < maxFramesInFlight; ++frame) {
            const vk::WriteDescriptorSet write{
                .dstSet = *descriptorSets_[frame],
                .dstBinding = 2,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                .pImageInfo = &skyInfo,
            };
            device_.getDevice().updateDescriptorSets(write, {});
        }
    }

    void Renderer::createStainMapResources() {
        constexpr uint32_t size = kLiquidStainMapSize;
        stainMapSampler_ = device_.getDevice().createSampler(vk::SamplerCreateInfo{
            .magFilter = vk::Filter::eLinear, .minFilter = vk::Filter::eLinear,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
            .maxLod = 0.0f,
        });
        for (StainMapSlot &slot : stainMapSlots_) {
            // RGBA8 unorm: the layer packs linear colour and amount per cell.
            slot.image = device_.getDevice().createImage(vk::ImageCreateInfo{
                .imageType = vk::ImageType::e2D, .format = vk::Format::eR8G8B8A8Unorm,
                .extent = {size, size, 1}, .mipLevels = 1, .arrayLayers = 1,
                .samples = vk::SampleCountFlagBits::e1, .tiling = vk::ImageTiling::eOptimal,
                .usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
                .sharingMode = vk::SharingMode::eExclusive, .initialLayout = vk::ImageLayout::eUndefined,
            });
            const vk::MemoryRequirements requirements = slot.image.getMemoryRequirements();
            slot.memory = device_.getDevice().allocateMemory(vk::MemoryAllocateInfo{
                .allocationSize = requirements.size,
                .memoryTypeIndex = util::vulkan::findMemoryType(device_, requirements.memoryTypeBits,
                                                                vk::MemoryPropertyFlagBits::eDeviceLocal),
            });
            slot.image.bindMemory(*slot.memory, 0);
            slot.view = device_.getDevice().createImageView(vk::ImageViewCreateInfo{
                .image = *slot.image, .viewType = vk::ImageViewType::e2D, .format = vk::Format::eR8G8B8A8Unorm,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            });
        }
    }

    void Renderer::uploadStainMap(vk::raii::CommandBuffer &commandBuffer, const uint32_t frameIndex) {
        StainMapSlot &slot = stainMapSlots_[frameIndex];
        const fluid::SurfaceLayer *layer = liquid_ != nullptr ? &liquid_->surface() : nullptr;
        const bool copy = layer != nullptr && layer->placements()[1].size == kLiquidStainMapSize &&
                          layer->stainMap().size() >= vk::DeviceSize{kLiquidStainMapSize} * kLiquidStainMapSize * 4;
        slot.holds = copy;
        if (slot.initialized && !copy)
            return;
        transitionImageLayout(commandBuffer, *slot.image, vk::ImageAspectFlagBits::eColor,
                              vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                              vk::PipelineStageFlagBits::eVertexShader | vk::PipelineStageFlagBits::eFragmentShader,
                              vk::AccessFlagBits::eShaderRead, vk::PipelineStageFlagBits::eTransfer,
                              vk::AccessFlagBits::eTransferWrite);
        if (copy) {
            // The layer's collect kernel wrote the map this frame.
            const vk::MemoryBarrier written{.srcAccessMask = vk::AccessFlagBits::eShaderWrite,
                                            .dstAccessMask = vk::AccessFlagBits::eTransferRead};
            commandBuffer.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eTransfer,
                                          {}, written, {}, {});
            const vk::BufferImageCopy region{
                .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .imageExtent = {kLiquidStainMapSize, kLiquidStainMapSize, 1},
            };
            commandBuffer.copyBufferToImage(layer->stainMap().handle(), *slot.image,
                                            vk::ImageLayout::eTransferDstOptimal, region);
        } else {
            // No liquid yet: nothing stained.
            commandBuffer.clearColorImage(*slot.image, vk::ImageLayout::eTransferDstOptimal,
                                          vk::ClearColorValue{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}},
                                          vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1});
        }
        transitionImageLayout(commandBuffer, *slot.image, vk::ImageAspectFlagBits::eColor,
                              vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eShaderReadOnlyOptimal,
                              vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite,
                              vk::PipelineStageFlagBits::eVertexShader | vk::PipelineStageFlagBits::eFragmentShader,
                              vk::AccessFlagBits::eShaderRead);
        slot.initialized = true;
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
        // Below this irradiance (float bits) a light adds a fraction of one
        // step of the final picture's 256, so standard.frag skips it.
        frameUniforms.counts.z = std::bit_cast<uint32_t>(0.002f / std::max(postProcess_->exposure(), 1.0e-4f));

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

            LampTile &lamp = lampTiles_[index];
            lamp.used = light.type != types::LightType::Directional && light.castsShadows && light.intensity > 0.0f;
            if (!lamp.used)
                continue;
            // One tile along the lamp's axis: the whole cone of a spot, and
            // the 150 degrees a point light shines most of its light into
            // (down, unless it is turned). Beyond it a point casts none.
            const float halfAngle = light.type == types::LightType::Spot
                ? std::clamp(std::acos(std::clamp(light.outerConeCos, -1.0f, 1.0f)) + glm::radians(1.0f),
                             glm::radians(5.0f), glm::radians(77.0f))
                : glm::radians(75.0f);
            // Past the lamp's own glass and housing.
            constexpr float kLampNear = 0.25f;
            const float lampFar = std::max(light.range > 0.0f ? light.range : 60.0f, 1.0f);
            const glm::vec3 up = std::abs(direction.y) > 0.99f ? glm::vec3{1.0f, 0.0f, 0.0f}
                                                                : glm::vec3{0.0f, 1.0f, 0.0f};
            const glm::mat4 projection = glm::perspectiveRH_ZO(2.0f * halfAngle, 1.0f, kLampNear, lampFar);
            lamp.viewProj = projection * glm::lookAtRH(light.position, light.position + direction, up);
            const float tileTexels = static_cast<float>(lampLive_->extent().width / kLampTilesAcross);
            constexpr float kLampWidth = 0.16f;
            lamp.params = {projection[2][2], projection[3][2], 2.0f * std::tan(halfAngle) / tileTexels, kLampWidth};
            frameUniforms.lampViewProj[index] = lamp.viewProj;
            frameUniforms.lampParams[index] = lamp.params;
            gpuLight.spotAndShadow.w = static_cast<float>(index + 1);
        }
        for (size_t index = frame.lights.size(); index < lampTiles_.size(); ++index)
            lampTiles_[index].used = false;

        if (shadowLightIndex) {
            const types::Light &keyLight = frame.lights[*shadowLightIndex];
            const glm::vec3 direction = normalizeOr(keyLight.directionToLight, {0.0f, 1.0f, 0.0f});
            const float shadowRadius = std::max(keyLight.shadowRadius, 0.1f);
            const float distance = std::max(keyLight.distance, shadowRadius + 0.1f);
            const glm::vec3 up = std::abs(direction.y) > 0.99f
                ? glm::vec3{1.0f, 0.0f, 0.0f}
                : glm::vec3{0.0f, 1.0f, 0.0f};
            const glm::mat4 cameraWorld = glm::inverse(frame.camera.view);
            const glm::vec3 cameraForward = -glm::normalize(glm::vec3{cameraWorld[2]});
            const glm::mat4 orientation = glm::lookAtRH(glm::vec3{0.0f}, -direction, up);
            const glm::mat4 worldFromLight = glm::inverse(orientation);
            const float cascadeTexels = static_cast<float>(std::max(shadowMap_->extent().width / 2, 1u));
            // Cascades nest around the camera: a few metres of sharp contact
            // shadow, out to the full shadow distance. Every cascade shares
            // the depth range of the largest, so tall casters (trees) far
            // above a small cascade still land in it.
            constexpr std::array<float, 4> kCascadeShare{0.05f, 0.15f, 0.4f, 1.0f};
            const float nearPlane = std::max(0.01f, distance - shadowRadius * 1.5f);
            const float farPlane = distance + shadowRadius * 1.5f;
            const bool kept = frame.spatialRevision != 0 && frame.instanced.empty();
            if (kept != cascadeKept_ || frame.spatialRevision != cascadeSceneRevision_)
                for (CascadeCache &cache : cascadeCache_)
                    cache.valid = false;
            cascadeKept_ = kept;
            cascadeSceneRevision_ = frame.spatialRevision;
            for (std::size_t cascade = 0; cascade < 4; ++cascade) {
                const float radius = std::max(shadowRadius * kCascadeShare[cascade], 2.0f);
                // Centred a little ahead of the camera (most of what is seen)
                // and snapped to whole texels in light space, so edges do
                // not crawl as it moves.
                glm::vec3 centre = glm::vec3{cameraWorld[3]} + cameraForward * (radius * 0.5f);
                const float texel = 2.0f * radius / cascadeTexels;
                glm::vec3 lightSpace = glm::vec3{orientation * glm::vec4{centre, 1.0f}};
                lightSpace.x = std::floor(lightSpace.x / texel) * texel;
                lightSpace.y = std::floor(lightSpace.y / texel) * texel;
                centre = glm::vec3{worldFromLight * glm::vec4{lightSpace, 1.0f}};
                // Near cascades every frame; cascade 2 on even frames, 3 on
                // every fourth (offset, so they never share a frame). The
                // atlas is undefined before its first read layout: draw all.
                CascadeCache &cache = cascadeCache_[cascade];
                // Cascade 0 (contact shadows) every frame; 1 on odd frames, 2 on
                // even ones, 3 on every fourth (odd) frame, so each frame
                // redraws about two. A camera move past 20% of a cascade's
                // radius (`stale`) still redraws it at once.
                const bool periodic = cascade == 0 || !shadowReadLayoutValid_ ||
                                      (cascade == 1 ? frameNumber_ % 2 == 1
                                       : cascade == 2 ? frameNumber_ % 2 == 0 : frameNumber_ % 4 == 3);
                const bool stale = !cache.valid || cache.radius != radius ||
                                   // A tenth of a degree, a quarter for what is only seen from afar.
                                   glm::dot(cache.direction, direction) < (cascade < 2 ? 0.9999985f : 0.99999f) ||
                                   glm::distance(cache.centre, centre) > radius * 0.2f;
                cascadeFixedDue_[cascade] = cascadeFixedDue_[cascade] || stale;
                if (stale || (periodic && !kept)) {
                    const glm::vec3 eye = centre + direction * distance;
                    const glm::mat4 lightView = glm::lookAtRH(eye, centre, up);
                    cache = {.viewProj = glm::orthoRH_ZO(-radius, radius, -radius, radius, nearPlane, farPlane) * lightView,
                             .params = glm::vec4{texel, radius, 0.0f, 0.0f},
                             .direction = direction,
                             .centre = centre,
                             .radius = radius,
                             .valid = true};
                }
                cascadeDue_[cascade] = periodic || stale;
                cascadeViewProj_[cascade] = cache.viewProj;
                frameUniforms.cascadeViewProj[cascade] = cache.viewProj;
                frameUniforms.cascadeParams[cascade] = cache.params;
            }
            // The widest cascade (atlas quadrant 3) serves the fog's shafts.
            frameUniforms.lightViewProj = cascadeViewProj_[3];
            frameUniforms.counts.y = static_cast<uint32_t>(*shadowLightIndex + 1);
        } else {
            // No shadow light: whatever the atlas held is meaningless next time.
            for (CascadeCache &cache : cascadeCache_)
                cache.valid = false;
            cascadeDue_.fill(true);
        }

        const glm::mat4 viewProjection = frame.camera.projection * frame.camera.view;
        frameUniforms.inverseViewProjection = glm::inverse(viewProjection);
        const SkySettings &sky = frame.sky;
        const auto safeDirection = [&](const glm::vec3 value) { return normalizeOr(value, {0.0f, 1.0f, 0.0f}); };
        frameUniforms.sunDirection = glm::vec4{safeDirection(sky.sunDirection), std::max(sky.sunIlluminance, 0.0f)};
        frameUniforms.sunColor = glm::vec4{glm::max(sky.sunTint, glm::vec3{0.0f}), std::max(sky.sunAngularRadius, 1.0e-4f)};
        frameUniforms.moonDirection = glm::vec4{safeDirection(sky.moonDirection), std::max(sky.moonIlluminance, 0.0f)};
        frameUniforms.moonParams = glm::vec4{std::max(sky.moonAngularRadius, 1.0e-4f), std::clamp(sky.moonPhase, 0.0f, 1.0f),
                                             std::max(sky.starIntensity, 0.0f), sky.time};
        frameUniforms.atmosphere = glm::vec4{std::max(sky.rayleigh, 0.0f), std::max(sky.mie, 0.0f),
                                             std::clamp(sky.mieAnisotropy, -0.99f, 0.99f),
                                             sky.enabled ? std::max(sky.ambientIntensity, 0.0f) : 0.0f};
        frameUniforms.groundAlbedo = glm::vec4{glm::clamp(sky.groundAlbedo, 0.0f, 1.0f), sky.enabled ? 1.0f : 0.0f};
        frameUniforms.fog = glm::vec4{sky.enabled ? std::max(sky.fogDensity, 0.0f) : 0.0f, std::max(sky.fogHeightFalloff, 0.0f),
                                      sky.fogBaseHeight, std::clamp(sky.fogAnisotropy, -0.99f, 0.99f)};
        frameUniforms.fogAlbedo = glm::vec4{glm::clamp(sky.fogAlbedo, 0.0f, 1.0f), std::max(sky.volumetricStrength, 0.0f)};
        frameUniforms.clouds = glm::vec4{std::clamp(sky.cloudCover, 0.0f, 1.0f), std::max(sky.cloudDensity, 0.0f),
                                         sky.cloudAltitude, std::max(sky.cloudThickness, 1.0f)};
        frameUniforms.cloudExtra = glm::vec4{sky.cloudOffset, sky.enabled && sky.clouds ? 1.0f : 0.0f,
                                             std::max(sky.volumetricDistance, 1.0f)};
        frameUniforms.wind = glm::vec4{sky.wind, std::max(sky.gustiness, 0.0f)};
        frameUniforms.cloudColor = glm::vec4{glm::max(sky.cloudColor, glm::vec3{0.0f}),
                                             std::max(sky.lampGlow, 0.0f)};

        if (sky.probes != nullptr && !sky.probes->lamps.empty() && sky.probeStrength > 0.0f) {
            // Nothing is recorded yet, so the set may still be rewritten;
            // recordLightProbes fills it before the scene reads it.
            if (probes_.size != sky.probes->size)
                createProbeTexture(sky.probes->size);
            frameUniforms.probeOrigin = glm::vec4{sky.probes->origin, sky.probeStrength};
            frameUniforms.probeSize = glm::vec4{glm::vec3{sky.probes->size}, 1.0f / std::max(sky.probes->spacing, 0.01f)};
        }

        const WeatherFrameData &weather = frame.weather;
        // The liquid stain map lies over the surface layer's level 1.
        bool stained = false;
        if (liquid_ != nullptr) {
            const fluid::SurfaceLayer::Placement &level = liquid_->surface().placements()[1];
            if (level.size == kLiquidStainMapSize) {
                const float cell = std::max(level.cellSize, 1.0e-3f);
                frameUniforms.liquidStainArea = glm::vec4{level.origin,
                                                          1.0f / (cell * static_cast<float>(kLiquidStainMapSize)), cell};
                stained = true;
            }
        }
        frameUniforms.weather = glm::vec4{std::clamp(std::max(weather.wetness, sky.wetness), 0.0f, 1.0f),
                                          std::clamp(std::max(weather.rain, sky.rain), 0.0f, 1.0f),
                                          sky.enabled ? sky.time : weather.time, stained ? 1.0f : 0.0f};

        // Grass colours and trampling, from whichever grass batch carries
        // them (every grass batch of a frame names the same data).
        frameUniforms.counts.w = 0;
        for (const InstanceBatch &batch : frame.instanced) {
            if (batch.grassFrame == nullptr)
                continue;
            const GrassFrameData &grass = *batch.grassFrame;
            std::ranges::copy(grass.tints, std::begin(frameUniforms.grassTint));
            const uint32_t touches = std::min<uint32_t>(grass.touchCount, GrassFrameData::kMaxTouches);
            std::copy_n(grass.touch.begin(), touches, std::begin(frameUniforms.grassTouch));
            std::copy_n(grass.touchInfo.begin(), touches, std::begin(frameUniforms.grassTouchInfo));
            frameUniforms.counts.w = touches;
            break;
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

        // Timestamp queries must be reset on the device before they are
        // written; this slot's range is reset here, read back next time this
        // slot comes round (after its fence).
        if (gpuStamps_) {
            commandBuffer.resetQueryPool(*timestampPool_, frameIndex * kGpuStages, kGpuStages);
            gpuStageWritten_[frameIndex] = true;
        }
        if (gpuTimingEnabled_) {
            gpu_markers::beginSlot(commandBuffer, frameIndex);
        }
        writeGpuStage(commandBuffer, frameIndex, Begin);
        ++gTriangles.frames;

        // Bodies first: the stains are laid on them as they stand now.
        recordSkinning(commandBuffer, frameIndex, frame);
        gpu_markers::mark(commandBuffer, "skinning");
        // Then the stains: every pass below may sample the atlases.
        recordStains(commandBuffer, frameIndex, assets, frame);
        gpu_markers::mark(commandBuffer, "stains");
        // The GPU liquid's step, then the liquids' particles and the
        // ellipsoids they are drawn as (a compute pre-pass), read by the
        // shadow pass and the scene pass.
        fluidRenderer_->beginCompute(frameIndex);
        if (liquid_ != nullptr && liquid_->due()) {
            try {
                liquidFrames_[frameIndex] = liquid_->record(*commandBuffer);
            } catch (const std::exception &error) {
                LOG_ERROR("the GPU liquid could not step and is switched off: {}", error.what());
                failedLiquid_ = std::move(liquid_);
                liquidFailed_ = true;
            }
        }
        gpu_markers::mark(commandBuffer, "liquidSim");
        fluidRenderer_->upload(commandBuffer, frameIndex, frame, liquid_.get());
        // After the liquid's step: the grass reads the stains it left.
        uploadStainMap(commandBuffer, frameIndex);
        writeGpuStage(commandBuffer, frameIndex, AfterPreparation);
        gpu_markers::mark(commandBuffer, "fluidPrep");
        // The light-space shadow pass runs first: its depth image is sampled
        // by the scene pass, wherever that one draws.
        findMovers(assets, frame);
        recordShadowPass(commandBuffer, frameIndex, assets, frame);
        gpu_markers::mark(commandBuffer, "sunShadow");
        recordLampShadows(commandBuffer, frameIndex, assets, frame);
        recordLightProbes(commandBuffer, frame);
        writeGpuStage(commandBuffer, frameIndex, AfterShadow);
        gpu_markers::mark(commandBuffer, "lampShadow");

        if (viewportExtent_) {
            // Offscreen mode: scene into this slot's target, then the window
            // pass that only carries the overlay (which samples the target).
            if (const RenderTarget *target = viewportSlots_[frameIndex].target.get()) {
                recordScenePass(commandBuffer, frameIndex, target->image(), target->view(),
                                target->extent(), target->extent(), target->depth(), assets, frame, true);
                transitionImageLayout(commandBuffer, target->image(), vk::ImageAspectFlagBits::eColor,
                                      vk::ImageLayout::eColorAttachmentOptimal,
                                      vk::ImageLayout::eShaderReadOnlyOptimal,
                                      vk::PipelineStageFlagBits::eColorAttachmentOutput,
                                      vk::AccessFlagBits::eColorAttachmentWrite,
                                      vk::PipelineStageFlagBits::eFragmentShader,
                                      vk::AccessFlagBits::eShaderRead);
            }

            if (device_.isHeadless()) {
                commandBuffer.end();
                return;
            }
            const vk::Image image = swapchain_.getImages()[imageIndex];
            const vk::ImageView imageView = swapchain_.getImageViews()[imageIndex];
            const auto extent = swapchain_.getExtent();
            transitionImageLayout(commandBuffer, image, vk::ImageAspectFlagBits::eColor,
                                  vk::ImageLayout::eUndefined,
                                  vk::ImageLayout::eColorAttachmentOptimal,
                                  vk::PipelineStageFlagBits::eColorAttachmentOutput,
                                  vk::AccessFlagBits::eNone,
                                  vk::PipelineStageFlagBits::eColorAttachmentOutput,
                                  vk::AccessFlagBits::eColorAttachmentWrite);
            recordOverlayPass(commandBuffer, frameIndex, imageView, extent);
        } else {
            const auto extent = swapchain_.getExtent();
            if (gpuTimingEnabled_) {
                // Says what size the scene really rendered at, once per change.
                static vk::Extent2D loggedScene, loggedOutput;
                const vk::Extent2D scene = sceneExtentFor(extent);
                if (scene != loggedScene || extent != loggedOutput) {
                    std::printf("[extent] scene %ux%u output %ux%u\n", scene.width, scene.height, extent.width, extent.height);
                    loggedScene = scene;
                    loggedOutput = extent;
                }
            }
            recordScenePass(commandBuffer, frameIndex, swapchain_.getImages()[imageIndex], swapchain_.getImageViews()[imageIndex],
                            sceneExtentFor(extent), extent, *depthBuffer_, assets, frame,
                            swapchain_.supportsTransferSource());
        }

        // The presentation engine reads the image, so it has to be handed
        // over in the present layout before the frame is submitted.
        transitionImageLayout(commandBuffer, swapchain_.getImages()[imageIndex], vk::ImageAspectFlagBits::eColor,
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
                                   const vk::Extent2D outputExtent,
                                   const DepthBuffer &depthBuffer,
                                   const VisualAssets &assets,
                                   const RenderFrame &frame,
                                   const bool colorIsTransferSource) {
        // `extent` is the scene (HDR) resolution; `outputExtent` is the final
        // image the tonemap, screen effects and UI write at. They are equal
        // unless renderScale_ < 1 shrinks the scene for the window path.
        constexpr vk::ClearValue clearValue{
            .color = {.float32 = std::array<float, 4>{0.05f, 0.05f, 0.08f, 1.0f}}
        };

        // The scene renders linear HDR radiance into this slot's own image;
        // PostProcess exposes and tonemaps it into `colorImage` afterwards.
        // This slot's fence has signalled, so its images may be rebuilt.
        postProcess_->prepare(frameIndex, extent, frame.post, depthBuffer.view(), depthBuffer.image(), outputExtent);
        atmosphere_->setViewProjection(frame.camera.projection * frame.camera.view);
        atmosphere_->prepare(frameIndex, extent, depthBuffer.view());
        const vk::DescriptorSet frameSet = *descriptorSets_[frameIndex];
        // The sky map (image lighting for everything below) and the clouds.
        atmosphere_->recordBeforeScene(commandBuffer, frameIndex, frameSet, frame.sky);
        writeGpuStage(commandBuffer, frameIndex, AfterSky);
        gpu_markers::mark(commandBuffer, "skyMap+clouds");
        transitionImageLayout(commandBuffer, postProcess_->sceneImage(frameIndex), vk::ImageAspectFlagBits::eColor,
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
                              // Last frame tested against it, sampled it (fog,
                              // post) and copied from it (autofocus).
                              vk::PipelineStageFlagBits::eLateFragmentTests |
                              vk::PipelineStageFlagBits::eFragmentShader |
                              vk::PipelineStageFlagBits::eTransfer,
                              vk::AccessFlagBits::eDepthStencilAttachmentWrite,
                              vk::PipelineStageFlagBits::eEarlyFragmentTests,
                              vk::AccessFlagBits::eDepthStencilAttachmentRead |
                              vk::AccessFlagBits::eDepthStencilAttachmentWrite);

        vk::RenderingAttachmentInfo colorAttachment;
        colorAttachment.imageView = postProcess_->sceneView(frameIndex);
        colorAttachment.imageLayout =
            vk::ImageLayout::eColorAttachmentOptimal;
        colorAttachment.loadOp = vk::AttachmentLoadOp::eClear;
        colorAttachment.storeOp = vk::AttachmentStoreOp::eStore;
        colorAttachment.clearValue = clearValue;

        vk::RenderingAttachmentInfo depthAttachment;
        depthAttachment.imageView = depthBuffer.view();
        depthAttachment.imageLayout = vk::ImageLayout::eDepthStencilAttachmentOptimal;
        depthAttachment.loadOp = vk::AttachmentLoadOp::eClear;
        // Kept: the fog samples it and the transparent pass tests against it.
        depthAttachment.storeOp = vk::AttachmentStoreOp::eStore;
        depthAttachment.clearValue = {.depthStencil = {.depth = 1.0f, .stencil = 0}};

        // The opaque pass also writes each pixel's ambient light, for the
        // ambient occlusion that follows it.
        transitionImageLayout(commandBuffer, postProcess_->ambientImage(frameIndex), vk::ImageAspectFlagBits::eColor,
                              vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal,
                              vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead,
                              vk::PipelineStageFlagBits::eColorAttachmentOutput,
                              vk::AccessFlagBits::eColorAttachmentWrite);
        vk::RenderingAttachmentInfo ambientAttachment;
        ambientAttachment.imageView = postProcess_->ambientView(frameIndex);
        ambientAttachment.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
        ambientAttachment.loadOp = vk::AttachmentLoadOp::eClear;
        ambientAttachment.storeOp = vk::AttachmentStoreOp::eStore;
        ambientAttachment.clearValue = vk::ClearValue{.color = {.float32 = std::array<float, 4>{0, 0, 0, 0}}};
        // And the surface (normal, roughness, reflectance) for the
        // screen-space reflections after it.
        transitionImageLayout(commandBuffer, postProcess_->surfaceImage(frameIndex), vk::ImageAspectFlagBits::eColor,
                              vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal,
                              vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead,
                              vk::PipelineStageFlagBits::eColorAttachmentOutput,
                              vk::AccessFlagBits::eColorAttachmentWrite);
        vk::RenderingAttachmentInfo surfaceAttachment;
        surfaceAttachment.imageView = postProcess_->surfaceView(frameIndex);
        surfaceAttachment.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
        surfaceAttachment.loadOp = vk::AttachmentLoadOp::eClear;
        surfaceAttachment.storeOp = vk::AttachmentStoreOp::eStore;
        surfaceAttachment.clearValue = vk::ClearValue{.color = {.float32 = std::array<float, 4>{0, 0, 0, 0}}};
        const std::array opaqueAttachments{colorAttachment, ambientAttachment, surfaceAttachment};

        vk::RenderingInfo renderingInfo;
        renderingInfo.renderArea = vk::Rect2D{{0, 0}, extent};
        renderingInfo.layerCount = 1;
        renderingInfo.colorAttachmentCount = static_cast<uint32_t>(opaqueAttachments.size());
        renderingInfo.pColorAttachments = opaqueAttachments.data();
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
        // Sets 2 and 3 (stains, wounds): instanced geometry has none; each item
        // binds its own.
        commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *pipeline_.getPipelineLayout(), 2,
                                         std::array{stainAtlases_->defaultSampleSet(), woundAtlases_->defaultSampleSet()}, {});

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

        // The near instanced foliage covers much of the ground in outdoor
        // views. Fill its depth before running the layered terrain material.
        gpu_markers::mark(commandBuffer, "opaque: begin");
        drawInstanced(commandBuffer, frameIndex, assets, frame, *pipeline_.getPipelineLayout(), false);
        gpu_markers::mark(commandBuffer, "opaque: foliage");
        drawSceneObjects(commandBuffer, frameIndex, assets, frame, *pipeline_.getPipelineLayout(),
                         true, false, false, pipeline_, glm::mat4{1.0f}, Casters::All, Surfaces::Solid);
        drawSceneObjects(commandBuffer, frameIndex, assets, frame, *pipeline_.getPipelineLayout(),
                         true, false, false, pipeline_, glm::mat4{1.0f}, Casters::All, Surfaces::Cutout);
        gpu_markers::mark(commandBuffer, "opaque: objects");
        // The sky lands only where no opaque geometry wrote depth.
        if (frame.sky.enabled)
            atmosphere_->recordSky(commandBuffer, frameIndex, frameSet, extent);
        commandBuffer.endRendering();
        // Intel's Windows driver keeps this pass's number of colour targets, and
        // crashes in the next pass without depth that has another number (the
        // screen passes: one). An empty pass with one and the depth resets it.
        static const bool intel = device_.getPhysicalDevice().getProperties().vendorID == 0x8086u;
        if (intel) {
            constexpr auto depthTests = vk::PipelineStageFlagBits::eEarlyFragmentTests |
                                        vk::PipelineStageFlagBits::eLateFragmentTests;
            const vk::MemoryBarrier written{
                .srcAccessMask = vk::AccessFlagBits::eDepthStencilAttachmentWrite,
                .dstAccessMask = vk::AccessFlagBits::eDepthStencilAttachmentRead |
                                 vk::AccessFlagBits::eDepthStencilAttachmentWrite};
            commandBuffer.pipelineBarrier(depthTests, depthTests, {}, written, {}, {});
            vk::RenderingAttachmentInfo kept;
            kept.imageView = depthBuffer.view();
            kept.imageLayout = vk::ImageLayout::eDepthStencilAttachmentOptimal;
            kept.loadOp = vk::AttachmentLoadOp::eLoad;
            kept.storeOp = vk::AttachmentStoreOp::eStore;
            commandBuffer.beginRendering(RenderPipeline::depthOnlyRendering(vk::Rect2D{{0, 0}, {1, 1}}, kept));
            commandBuffer.endRendering();
        }
        writeGpuStage(commandBuffer, frameIndex, AfterOpaque);
        gpu_markers::mark(commandBuffer, "opaque: sky");

        // Opaque depth is final: from here it is sampled (fog, soft
        // particles) and only tested (transparents), never written.
        transitionImageLayout(commandBuffer, depthBuffer.image(), vk::ImageAspectFlagBits::eDepth,
                              vk::ImageLayout::eDepthStencilAttachmentOptimal,
                              vk::ImageLayout::eDepthStencilReadOnlyOptimal,
                              vk::PipelineStageFlagBits::eLateFragmentTests,
                              vk::AccessFlagBits::eDepthStencilAttachmentWrite,
                              vk::PipelineStageFlagBits::eEarlyFragmentTests | vk::PipelineStageFlagBits::eFragmentShader,
                              vk::AccessFlagBits::eDepthStencilAttachmentRead | vk::AccessFlagBits::eShaderRead);
        recordVelocity(commandBuffer, frameIndex, assets, frame, depthBuffer, extent);
        // Occluded sky light comes off the opaque scene before the fog lands.
        postProcess_->recordAmbientOcclusion(commandBuffer, frameIndex, frame);
        gpu_markers::mark(commandBuffer, "gtao");
        // Mirror what is on screen into wet and smooth surfaces (before the
        // fog, which then lies over the reflection as over the surface).
        postProcess_->recordReflections(commandBuffer, frameIndex, frame, atmosphere_->skyMapView(),
                                        atmosphere_->skyMapSampler());
        gpu_markers::mark(commandBuffer, "ssr");
        // Liquid lying on surfaces (blood, puddles, oil) is part of the
        // surface: on it before the fog lands.
        fluidRenderer_->recordSurface(commandBuffer, frameIndex, frame, postProcess_->sceneImage(frameIndex), extent,
                                      postProcess_->sceneView(frameIndex), depthBuffer.view(), frameSet,
                                      atmosphere_->skyMapView(), atmosphere_->skyMapSampler(), liquid_.get());
        gpu_markers::mark(commandBuffer, "fluidSurface");
        // Liquids: one smooth surface each over the lit opaque scene (they
        // refract and reflect it), written into the scene depth too, so the
        // fog lands on them and the lens passes see them.
        fluidRenderer_->record(commandBuffer, frameIndex, frame, postProcess_->sceneImage(frameIndex), extent,
                               postProcess_->sceneView(frameIndex), depthBuffer.image(), depthBuffer.view(), frameSet,
                               atmosphere_->skyMapView(), atmosphere_->skyMapSampler());
        gpu_markers::mark(commandBuffer, "fluid");
        atmosphere_->recordFog(commandBuffer, frameIndex, frameSet, frame.sky);
        gpu_markers::mark(commandBuffer, "fogVolume");

        // Second pass over the same images: fog over everything opaque (and
        // the sky), then transparent geometry, which is not written to depth.
        renderingInfo.colorAttachmentCount = 1;
        renderingInfo.pColorAttachments = &colorAttachment;
        colorAttachment.loadOp = vk::AttachmentLoadOp::eLoad;
        depthAttachment.loadOp = vk::AttachmentLoadOp::eLoad;
        depthAttachment.storeOp = vk::AttachmentStoreOp::eNone;
        depthAttachment.imageLayout = vk::ImageLayout::eDepthStencilReadOnlyOptimal;
        commandBuffer.beginRendering(renderingInfo);
        commandBuffer.setViewport(0, viewport);
        commandBuffer.setScissor(0, scissor);
        // See-through things that lie against something solid (grime on a
        // wall, glass in a window, a fighter's lashes) go under the haze with
        // it: drawn after, they stood out of it at full strength. The rest may
        // hang in front of a far background whose haze is not theirs.
        commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *pipeline_.getPipelineLayout(), 0,
                                         sets, {});
        drawSceneObjects(commandBuffer, frameIndex, assets, frame, *pipeline_.getPipelineLayout(),
                         true, true, false, pipeline_, glm::mat4{1.0f}, Casters::Fixed);
        atmosphere_->recordFogApply(commandBuffer, frameIndex, frameSet, extent, frame.sky);
        // The atmosphere's pipeline layout differs; bind the frame set for the
        // scene programs again.
        commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *pipeline_.getPipelineLayout(), 0,
                                         sets, {});
        drawSceneObjects(commandBuffer, frameIndex, assets, frame, *pipeline_.getPipelineLayout(),
                         true, true, false, pipeline_, glm::mat4{1.0f}, Casters::Moving);
        particleRenderer_->record(commandBuffer, frameIndex, frame, extent, depthBuffer.view(), frameSet);
        commandBuffer.endRendering();
        writeGpuStage(commandBuffer, frameIndex, AfterFog);
        gpu_markers::mark(commandBuffer, "fogApply+transparent");

        // HDR -> bloom, exposure, tonemapping -> the output image. The tonemap
        // samples the scene HDR (at `extent`) through a linear sampler and
        // writes `outputExtent`, upscaling the render-scaled scene to native.
        postProcess_->record(commandBuffer, frameIndex, colorImage, colorView, outputExtent, frame);
        writeGpuStage(commandBuffer, frameIndex, AfterPost);
        gpu_markers::mark(commandBuffer, "tonemap/aa");

        // Screen effects and UI go over the finished scene at native
        // resolution, so vignettes and HUD stay crisp above the upscaled scene.
        screenEffects_->record(commandBuffer, frameIndex, colorImage, colorView, outputExtent,
                               colorIsTransferSource, frame.vignettes);
        gpu_markers::mark(commandBuffer, "screenFx");
        // The UI goes over everything, vignettes included.
        uiOverlay_->record(commandBuffer, frameIndex, colorView, outputExtent, frame.ui);
        writeGpuStage(commandBuffer, frameIndex, End);
        gpu_markers::mark(commandBuffer, "ui");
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
        renderingInfo.renderArea = vk::Rect2D{{0, 0}, extent};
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

    void Renderer::invalidateTemporalHistory() noexcept {
        if (postProcess_) postProcess_->invalidateHistory();
        if (atmosphere_) atmosphere_->invalidateHistory();
        previousPartsViewProj_.reset();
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

    void Renderer::reserveRing(DeformedVertexRing &ring, const vk::DeviceSize needed) {
        if (needed <= ring.capacity)
            return;
        // This slot's fence has signalled, so its old buffer is idle.
        const vk::DeviceSize capacity = std::max<vk::DeviceSize>(needed + needed / 2, 64 * 1024);
        if (ring.mapped != nullptr)
            ring.memory.unmapMemory();
        ring.mapped = nullptr;
        ring.buffer = nullptr;
        ring.memory = nullptr;
        auto allocation = util::vulkan::createBuffer(
            device_, capacity, vk::BufferUsageFlagBits::eVertexBuffer,
            vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
        ring.memory = std::move(allocation.memory);
        ring.buffer = std::move(allocation.buffer);
        ring.capacity = capacity;
        ring.mapped = ring.memory.mapMemory(0, capacity);
    }

    void Renderer::growGrassPool(const uint32_t atLeast) {
        const uint32_t capacity = std::max({grassPool_.capacity * 2, grassPool_.capacity + atLeast, 64u * 1024u});
        const vk::DeviceSize bytes = vk::DeviceSize{capacity} * sizeof(GrassClump);
        constexpr auto usage = vk::BufferUsageFlagBits::eVertexBuffer;
        constexpr auto hostCoherent = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
        // Unified memory (Apple, integrated GPUs) and resizable-BAR discrete
        // cards offer memory that is both fast for the GPU and mappable;
        // elsewhere plain host memory, which the GPU reads over the bus.
        util::vulkan::BufferAllocation allocation;
        try {
            allocation = util::vulkan::createBuffer(device_, bytes, usage,
                                                    hostCoherent | vk::MemoryPropertyFlagBits::eDeviceLocal);
        } catch (const std::runtime_error &) {
            allocation = util::vulkan::createBuffer(device_, bytes, usage, hostCoherent);
        }
        void *mapped = allocation.memory.mapMemory(0, bytes);
        if (grassPool_.capacity > 0) {
            std::memcpy(mapped, grassPool_.mapped, vk::DeviceSize{grassPool_.capacity} * sizeof(GrassClump));
            // Frames already recorded still bind the old buffer.
            grassPool_.retired.push_back({.buffer = std::move(grassPool_.buffer), .memory = std::move(grassPool_.memory),
                                          .until = frameNumber_ + maxFramesInFlight});
        }
        const uint32_t added = capacity - grassPool_.capacity;
        const uint32_t addedFirst = grassPool_.capacity;
        grassPool_.buffer = std::move(allocation.buffer);
        grassPool_.memory = std::move(allocation.memory);
        grassPool_.mapped = mapped;
        grassPool_.capacity = capacity;
        freeGrass({.first = addedFirst, .count = added});
    }

    uint32_t Renderer::allocateGrass(const uint32_t count) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            for (auto it = grassPool_.free.begin(); it != grassPool_.free.end(); ++it) {
                if (it->count < count)
                    continue;
                const uint32_t first = it->first;
                it->first += count;
                it->count -= count;
                if (it->count == 0)
                    grassPool_.free.erase(it);
                return first;
            }
            growGrassPool(count);
        }
        throw std::logic_error("grass pool growth did not make room");
    }

    void Renderer::freeGrass(const GrassPool::Range range) {
        auto &free = grassPool_.free;
        auto it = std::ranges::lower_bound(free, range.first, {}, &GrassPool::Range::first);
        it = free.insert(it, range);
        // Merge with the neighbours so the list stays short and ranges large.
        if (const auto next = std::next(it); next != free.end() && it->first + it->count == next->first) {
            it->count += next->count;
            free.erase(next);
        }
        if (it != free.begin()) {
            const auto previous = std::prev(it);
            if (previous->first + previous->count == it->first) {
                previous->count += it->count;
                free.erase(it);
            }
        }
    }

    uint32_t Renderer::residentGrass(const uint64_t key, const std::span<const GrassClump> clumps) {
        const auto count = static_cast<uint32_t>(clumps.size());
        if (const auto found = grassPool_.entries.find(key); found != grassPool_.entries.end()) {
            if (found->second.range.count == count) {
                found->second.lastUsed = frameNumber_;
                return found->second.range.first;
            }
            // Keys are fresh per rebuilt list, so this is defensive: a list
            // that changed size under its key is copied in again. The old
            // range may still be read by frames in flight, so it is left to
            // age out under a key no batch names.
            const GrassPool::Entry stale = found->second;
            grassPool_.entries.erase(found);
            grassPool_.entries.emplace(~key ^ frameNumber_, stale);
        }
        const uint32_t first = allocateGrass(count);
        std::memcpy(static_cast<GrassClump *>(grassPool_.mapped) + first, clumps.data(), clumps.size_bytes());
        grassPool_.entries[key] = {.range = {.first = first, .count = count}, .lastUsed = frameNumber_};
        return first;
    }

    void Renderer::collectGrass() {
        // Not drawn for kGrassEvictFrames frames: every frame that drew it
        // has finished (only maxFramesInFlight can be pending).
        std::erase_if(grassPool_.entries, [&](const auto &entry) {
            if (entry.second.lastUsed + kGrassEvictFrames >= frameNumber_)
                return false;
            freeGrass(entry.second.range);
            return true;
        });
        std::erase_if(grassPool_.retired, [&](const GrassPool::Retired &old) { return old.until < frameNumber_; });
    }

    void Renderer::uploadInstances(const uint32_t frameIndex, const VisualAssets &assets, const RenderFrame &frame) {
        // Grass first: make each batch's tile resident (a copy only the first
        // time a tile is seen) and note where it lives.
        grassFirst_.assign(frame.instanced.size(), 0);
        for (std::size_t index = 0; index < frame.instanced.size(); ++index) {
            const InstanceBatch &batch = frame.instanced[index];
            if (!batch.grassClumps.empty())
                grassFirst_[index] = residentGrass(batch.residentKey, batch.grassClumps);
        }
        collectGrass();

        DeformedVertexRing &ring = instanceRings_[frameIndex];
        ring.offsets.assign(frame.instanced.size(), kNoDeformation);
        instanceCounts_[frameIndex].assign(frame.instanced.size(), 0);
        auto &shadows = shadowInstances_[frameIndex];
        for (auto &cascade : shadows) {
            cascade.offsets.assign(frame.instanced.size(), kNoDeformation);
            cascade.counts.assign(frame.instanced.size(), 0);
        }
        const bool hasShadow = std::ranges::any_of(frame.lights, [](const types::Light &light) {
            return light.type == types::LightType::Directional && light.castsShadows;
        });
        vk::DeviceSize needed = 0;
        for (const InstanceBatch &batch : frame.instanced) {
            needed += batch.transforms.size() * sizeof(MeshInstanceData);
            if (hasShadow && batch.castsShadows)
                for (uint32_t c = 0; c < 4; ++c)
                    if (batch.shadowCascades & (1u << c))
                        needed += batch.transforms.size() * sizeof(MeshInstanceData);
        }
        if (needed == 0)
            return;
        reserveRing(ring, needed);
        vk::DeviceSize offset = 0;
        auto *bytes = static_cast<std::byte *>(ring.mapped);
        const float windSpeed = glm::length(glm::vec2{frame.sky.wind.x, frame.sky.wind.z});
        const glm::vec2 along = glm::vec2{frame.sky.wind.x, frame.sky.wind.z} / std::max(windSpeed, 1.0e-3f);
        const auto append = [&](const glm::mat4 &model, const InstanceBatch &batch) {
            const MeshInstanceData instance{model, instanceWind({model[3].x, model[3].z}, along, windSpeed, frame.sky, batch)};
            std::memcpy(bytes + offset, &instance, sizeof(instance));
            offset += sizeof(instance);
        };
        const glm::mat4 mainViewProj = frame.projectionUnjittered * frame.camera.view;
        // Can this instance's padded local AABB touch the clip volume of `vp`
        // (Vulkan: -w <= x,y <= w and 0 <= z <= w)? The padding covers the
        // wind's displacement, so a bending plant is never clipped early. One
        // test serves the camera and every shadow cascade.
        const auto instanceInClip = [](const glm::mat4 &vp, const glm::mat4 &model,
                                       const glm::vec3 center, const glm::vec3 extent, const float padding) {
            const glm::vec4 clip = vp * (model * glm::vec4{center, 1.0f});
            const glm::mat4 m = vp * model;
            glm::vec4 radius{};
            for (int axis = 0; axis < 4; ++axis)
                radius[axis] = std::abs(m[0][axis]) * extent.x + std::abs(m[1][axis]) * extent.y +
                               std::abs(m[2][axis]) * extent.z + padding *
                               (std::abs(vp[0][axis]) + std::abs(vp[1][axis]) + std::abs(vp[2][axis]));
            return !(clip.x + radius.x < -clip.w - radius.w || clip.x - radius.x > clip.w + radius.w ||
                     clip.y + radius.y < -clip.w - radius.w || clip.y - radius.y > clip.w + radius.w ||
                     clip.z + radius.z < 0.0f || clip.z - radius.z > clip.w + radius.w);
        };
        for (std::size_t index = 0; index < frame.instanced.size(); ++index) {
            const InstanceBatch &batch = frame.instanced[index];
            if (batch.transforms.empty())
                continue;
            const auto &mesh = assets.mesh(batch.mesh);
            const glm::vec3 center = (mesh.boundsMin() + mesh.boundsMax()) * 0.5f;
            const glm::vec3 extent = (mesh.boundsMax() - mesh.boundsMin()) * 0.5f;
            // Conservative bound on windOffset, including vertical bending
            // and flutter. The shaders clamp the plant height to at least .01.
            const float sway = std::max(batch.windSway, 0.0f) * windSpeed;
            const float flutter = std::max(batch.flutter, 0.0f) * windSpeed;
            const float padding = 4.0f * sway + 3.0f * flutter +
                                  8.0f * sway * sway / std::max(batch.plantHeight, 0.01f);

            // Camera pass: compact the instances that can touch the view
            // frustum into the ring; the rest never reach the GPU. A
            // shadow-only batch is not drawn in the camera pass, so skip it.
            if (!batch.shadowOnly) {
                const vk::DeviceSize start = offset;
                uint32_t visible = 0;
                for (const glm::mat4 &model : batch.transforms) {
                    if (!instanceInClip(mainViewProj, model, center, extent, padding))
                        continue;
                    append(model, batch);
                    ++visible;
                }
                ring.offsets[index] = visible ? start : kNoDeformation;
                instanceCounts_[frameIndex][index] = visible;
            }

            if (!hasShadow || !batch.castsShadows)
                continue;
            for (uint32_t c = 0; c < 4; ++c) {
                // A kept cascade is not redrawn this frame: nothing to cull.
                if ((batch.shadowCascades & (1u << c)) == 0 || !cascadeDue_[c])
                    continue;
                auto &shadow = shadows[c];
                shadow.offsets[index] = offset;
                const glm::mat4 &vp = cascadeViewProj_[c];
                for (const glm::mat4 &model : batch.transforms) {
                    if (!instanceInClip(vp, model, center, extent, padding))
                        continue;
                    append(model, batch);
                    ++shadow.counts[index];
                }
                if (shadow.counts[index] == 0)
                    shadow.offsets[index] = kNoDeformation;
            }
        }
    }

    void Renderer::drawInstanced(vk::raii::CommandBuffer &commandBuffer, const uint32_t frameIndex,
                                 const VisualAssets &assets, const RenderFrame &frame,
                                 const vk::PipelineLayout &pipelineLayout, const bool shadowPass,
                                 const glm::mat4 &shadowViewProj, const uint32_t cascade) const {
        const DeformedVertexRing &ring = instanceRings_[frameIndex];
        vk::Pipeline boundPipeline{};
        // Set 2 (stains): drawSceneObjects leaves the last item's atlas bound;
        // instances have none.
        if (!shadowPass && !frame.instanced.empty())
            commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipelineLayout, 2,
                                             std::array{stainAtlases_->defaultSampleSet(), woundAtlases_->defaultSampleSet()}, {});
        // Grass draws come in runs of one kind over many tiles: only the
        // first instance differs, so mesh, material and push constants are
        // bound once per run.
        const GrassFrameData *grass = nullptr;
        for (const auto &batch : frame.instanced) {
            if ((grass = batch.grassFrame)) break;
        }
        std::optional<MeshId> grassMesh;
        vk::DescriptorSet grassMaterial{};
        std::optional<std::array<glm::vec4, 6>> grassPushed;
        static const bool skipGrass = std::getenv("YORK_NO_GRASS") != nullptr;
        static const bool skipTrees = std::getenv("YORK_NO_TREES") != nullptr;
        for (std::size_t index = 0; index < frame.instanced.size(); ++index) {
            const InstanceBatch &batch = frame.instanced[index];
            if (batch.shadowOnly && !shadowPass)
                continue;
            if (!batch.grassClumps.empty()) {
                if (batch.grassCount == 0 || skipGrass)
                    continue;
                if (shadowPass && (!batch.castsShadows || (batch.shadowCascades & (1u << cascade)) == 0 ||
                                   !sphereInClip(shadowViewProj, batch.grassBounds)))
                    continue;
                const vk::Pipeline wanted = shadowPass ? *pipeline_.getGrassShadowPipeline(batch.opaqueClumps)
                                                       : *pipeline_.getGrassPipeline(batch.opaqueClumps);
                if (wanted != boundPipeline) {
                    commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, wanted);
                    boundPipeline = wanted;
                    grassPushed.reset();
                }
                const MeshId meshId = shadowPass && batch.shadowMesh ? *batch.shadowMesh : batch.mesh;
                const auto &mesh = assets.mesh(meshId);
                if (grassMesh != meshId) {
                    const std::array<vk::Buffer, 2> buffers{mesh.geometry().getVertexBuffer(), *grassPool_.buffer};
                    const std::array<vk::DeviceSize, 2> offsets{0, 0};
                    commandBuffer.bindVertexBuffers(0, buffers, offsets);
                    commandBuffer.bindIndexBuffer(mesh.geometry().getIndexBuffer(), 0, vk::IndexType::eUint32);
                    grassMesh = meshId;
                }
                const glm::vec4 params{std::max(batch.windSway, 0.0f), std::max(batch.plantHeight, 0.01f),
                                       std::max(batch.flutter, 0.0f), std::max(batch.swayFrequency, 0.0f)};
                // Main pass: grass.vert reads the LOD from the (otherwise
                // unused) model slot. Shadow: the cascade, wind, then the LOD.
                // Each blade otherwise tests every interaction at every
                // vertex. The batch sphere encloses all the clump roots.
                // Pack the mask above the colour flag for both pipelines.
                static_assert(GrassFrameData::kMaxTouches < 23);
                uint32_t mask = 0;
                if (grass) {
                    for (uint32_t i = 0; i < std::min<uint32_t>(grass->touchCount, GrassFrameData::kMaxTouches); ++i) {
                        const glm::vec4 &touch = grass->touch[i];
                        const glm::vec4 &sphere = batch.grassBounds;
                        const glm::vec2 delta{touch.x - sphere.x, touch.z - sphere.z};
                        const float reach = touch.w + sphere.w;
                        if (sphere.w <= 0.0f || glm::dot(delta, delta) <= reach * reach)
                            mask |= 1u << i;
                    }
                }
                glm::vec4 lod = batch.grassLod;
                lod.w = static_cast<float>((mask << 1u) | (lod.w > 0.5f ? 1u : 0u));
                const std::array<glm::vec4, 6> push = shadowPass
                    ? std::array<glm::vec4, 6>{shadowViewProj[0], shadowViewProj[1], shadowViewProj[2], shadowViewProj[3],
                                               params, lod}
                    : std::array<glm::vec4, 6>{lod, glm::vec4{0.0f}, glm::vec4{0.0f}, glm::vec4{0.0f},
                                               batch.color, params};
                if (grassPushed != push) {
                    commandBuffer.pushConstants(pipelineLayout,
                        shadowPass ? vk::ShaderStageFlagBits::eVertex
                                   : vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                        0, sizeof(push), push.data());
                    grassPushed = push;
                }
                for (const auto &primitive : mesh.primitives()) {
                    const std::optional<MaterialId> materialId = batch.materialOverride
                        ? batch.materialOverride
                        : primitive.materialIndex
                        ? std::optional<MaterialId>{MaterialId{static_cast<uint64_t>(*primitive.materialIndex) + 1}}
                        : std::nullopt;
                    const vk::DescriptorSet material = materialId ? assets.materialDescriptorSet(*materialId)
                                                                  : assets.fallbackDescriptorSet();
                    if (material != grassMaterial) {
                        commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipelineLayout, 1,
                                                         std::array{material}, {});
                        grassMaterial = material;
                    }
                    commandBuffer.drawIndexed(primitive.indexCount, batch.grassCount, primitive.firstIndex, 0,
                                              grassFirst_[index]);
                    (shadowPass ? gTriangles.shadow : gTriangles.grass) +=
                        std::uint64_t{primitive.indexCount / 3} * batch.grassCount;
                }
                continue;
            }
            // Leaving a grass run: its vertex buffers and material are not
            // what the next grass run will find bound.
            grassMesh.reset();
            grassMaterial = vk::DescriptorSet{};
            grassPushed.reset();
            if (skipTrees && !shadowPass)
                continue;
            const auto &shadow = shadowInstances_[frameIndex][cascade];
            const vk::DeviceSize instanceOffset = shadowPass ? shadow.offsets[index] : ring.offsets[index];
            if (instanceOffset == kNoDeformation)
                continue;
            // Grass uses the lean grass pipeline, trees and other instanced
            // geometry the hero instanced one; the shadow pass is depth-only,
            // so both share its program. Rebind only when it changes.
            const vk::Pipeline wanted = shadowPass ? *pipeline_.getInstancedShadowPipeline()
                : batch.grassShader ? *pipeline_.getFoliagePipeline()
                                    : *pipeline_.getInstancedPipeline();
            if (wanted != boundPipeline) {
                commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, wanted);
                boundPipeline = wanted;
            }
            const auto &mesh = assets.mesh(batch.mesh);
            const std::array<vk::Buffer, 2> buffers{mesh.geometry().getVertexBuffer(), *ring.buffer};
            const std::array<vk::DeviceSize, 2> offsets{0, instanceOffset};
            commandBuffer.bindVertexBuffers(0, buffers, offsets);
            commandBuffer.bindIndexBuffer(mesh.geometry().getIndexBuffer(), 0, vk::IndexType::eUint32);
            const glm::vec4 params{std::max(batch.windSway, 0.0f), std::max(batch.plantHeight, 0.01f),
                                   std::max(batch.flutter, 0.0f), std::max(batch.swayFrequency, 0.0f)};
            std::optional<glm::vec4> pushedWind;
            const auto instances = shadowPass ? shadow.counts[index] : instanceCounts_[frameIndex][index];
            for (const auto &primitive : mesh.primitives()) {
                const std::optional<MaterialId> materialId = batch.materialOverride
                    ? batch.materialOverride
                    : primitive.materialIndex
                    ? std::optional<MaterialId>{MaterialId{static_cast<uint64_t>(*primitive.materialIndex) + 1}}
                    : std::nullopt;
                glm::vec4 primitiveWind = params;
                if (batch.canopyWind && (params.x > 0.0f || params.z > 0.0f)) {
                    const auto *material = materialId ? &assets.material(*materialId) : nullptr;
                    const bool foliage = material && (material->foliage ||
                        (material->doubleSided && material->alphaMode == types::MaterialAlphaMode::Mask));
                    if (!foliage) primitiveWind.x = primitiveWind.z = 0.0f;
                }
                if (pushedWind != primitiveWind) {
                    if (shadowPass) {
                        struct { glm::mat4 model; glm::vec4 params; } constants{shadowViewProj, primitiveWind};
                        commandBuffer.pushConstants(pipelineLayout, vk::ShaderStageFlagBits::eVertex,
                                                    0, sizeof(constants), &constants);
                    } else {
                        struct { glm::mat4 model; glm::vec4 color; glm::vec4 params; } constants{
                            glm::mat4{1.0f}, batch.color, primitiveWind};
                        commandBuffer.pushConstants(pipelineLayout,
                            vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                            0, sizeof(constants), &constants);
                    }
                    pushedWind = primitiveWind;
                }
                // Both passes read the material (the shadow one for alpha masks).
                const std::array materialSets{materialId ? assets.materialDescriptorSet(*materialId)
                                                         : assets.fallbackDescriptorSet()};
                commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipelineLayout, 1,
                                                 materialSets, {});
                commandBuffer.drawIndexed(primitive.indexCount, instances, primitive.firstIndex, 0, 0);
                (shadowPass ? gTriangles.shadow : gTriangles.trees) +=
                    std::uint64_t{primitive.indexCount / 3} * instances;
            }
        }
    }

    std::size_t Renderer::nonSpatialCount(std::size_t size) const {
        if (sceneVisibility_.nodes.empty()) return size;
        return sceneVisibility_.uncached.size() + size - sceneVisibility_.prefix;
    }

    std::size_t Renderer::nonSpatialIndex(std::size_t i) const {
        if (sceneVisibility_.nodes.empty()) return i;
        const auto n = sceneVisibility_.uncached.size();
        return i < n ? sceneVisibility_.uncached[i] : sceneVisibility_.prefix + (i - n);
    }

    vk::DeviceSize Renderer::deformedOffset(uint32_t slot, std::size_t item) const {
        if (!sceneVisibility_.nodes.empty()) {
            const auto &offsets = indexedDeformedOffsets_[slot];
            const auto at = offsets.find(item);
            return at != offsets.end() ? at->second : kNoDeformation;
        }
        const auto &offsets = skinned().offsets;
        return item < offsets.size() ? offsets[item] : kNoDeformation;
    }

    void Renderer::uploadDeformedVertices(const uint32_t frameIndex, const RenderFrame &frame) {
        ringNow_ = (ringNow_ + 1) % deformedRings_.size();
        DeformedVertexRing &ring = deformedRings_[ringNow_];
        const bool indexed = !sceneVisibility_.nodes.empty();
        auto &sparse = indexedDeformedOffsets_[frameIndex];
        sparse.clear();
        ring.cutAway.clear();
        skinDispatches_.clear();
        deformedCopies_.clear();
        if (!indexed)
            ring.offsets.assign(frame.items.size(), kNoDeformation);
        const auto count = nonSpatialCount(frame.items.size());
        vk::DeviceSize needed = 0, copied = 0;
        std::size_t matrices = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const auto &item = frame.items[nonSpatialIndex(i)];
            if (!item.visible || !item.deforms())
                continue;
            needed += item.ownVertices() * sizeof(types::Vertex);
            if (item.skin != nullptr)
                matrices += item.skinMatrices.size();
            else
                copied += item.deformedVertices.size_bytes();
        }
        if (needed == 0)
            return;
        if (needed > ring.capacity) {
            // This slot's fence has signalled, so its old buffer is idle.
            const vk::DeviceSize capacity = std::max<vk::DeviceSize>(needed + needed / 2, 64 * 1024);
            ring.buffer = nullptr;
            ring.memory = nullptr;
            auto allocation = util::vulkan::createBuffer(
                device_, capacity, vk::BufferUsageFlagBits::eVertexBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
                    vk::BufferUsageFlagBits::eTransferDst, vk::MemoryPropertyFlagBits::eDeviceLocal);
            ring.memory = std::move(allocation.memory);
            ring.buffer = std::move(allocation.buffer);
            ring.capacity = capacity;
        }
        const auto reserve = [this](compute::Buffer &buffer, const vk::DeviceSize bytes) {
            if (bytes > buffer.size())
                buffer = compute::Buffer{device_, bytes + bytes / 2, compute::Memory::Shared};
        };
        reserve(deformedStaging_[frameIndex], copied);
        reserve(skinMatrices_[frameIndex], matrices * sizeof(glm::mat4));
        auto *staging = static_cast<std::byte *>(deformedStaging_[frameIndex].mapped());
        auto *joints = static_cast<glm::mat4 *>(skinMatrices_[frameIndex].mapped());
        vk::DeviceSize offset = 0, stagingOffset = 0;
        uint32_t firstMatrix = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const auto index = nonSpatialIndex(i);
            const RenderItem &item = frame.items[index];
            if (!item.visible || !item.deforms())
                continue;
            const vk::DeviceSize bytes = item.ownVertices() * sizeof(types::Vertex);
            bool cut;
            if (item.skin != nullptr) {
                std::ranges::copy(item.skinMatrices, joints + firstMatrix);
                skinDispatches_.push_back({item.skin->key, static_cast<uint32_t>(item.ownVertices()), firstMatrix,
                                           static_cast<uint32_t>(item.skinMatrices.size()),
                                           static_cast<uint32_t>(offset / sizeof(float))});
                firstMatrix += static_cast<uint32_t>(item.skinMatrices.size());
                cut = !item.skin->hidden.empty();
            } else {
                std::memcpy(staging + stagingOffset, item.deformedVertices.data(), bytes);
                deformedCopies_.push_back({.srcOffset = stagingOffset, .dstOffset = offset, .size = bytes});
                stagingOffset += bytes;
                // HideUnder marks the skin it cuts away with a negative alpha.
                cut = std::ranges::any_of(item.deformedVertices, [](const types::Vertex &v) { return v.color.a < 0.0f; });
            }
            if (cut)
                ring.cutAway.push_back(offset);
            if (indexed) sparse.emplace(index, offset);
            else ring.offsets[index] = offset;
            offset += bytes;
        }
    }

    void Renderer::recordSkinning(vk::raii::CommandBuffer &commandBuffer, const uint32_t frameIndex,
                                  const RenderFrame &frame) {
        // A skin nobody has named for a while goes; no frame in flight reads it.
        constexpr uint64_t kKeep = 240;
        std::erase_if(restingSkins_, [&](const auto &entry) { return entry.second.used + kKeep < frameNumber_; });
        for (auto &[key, resting] : restingSkins_)
            if (resting.vertexStaging.valid() && resting.uploaded + maxFramesInFlight < frameNumber_)
                resting.vertexStaging = {}, resting.influenceStaging = {};
        if (skinDispatches_.empty() && deformedCopies_.empty())
            return;
        const vk::CommandBuffer commands = *commandBuffer;
        const DeformedVertexRing &ring = deformedRings_[ringNow_];
        bool uploaded = false;
        for (const RenderItem &item : frame.items) {
            if (item.skin == nullptr)
                continue;
            RestingSkin &resting = restingSkins_[item.skin->key];
            resting.used = frameNumber_;
            if (resting.vertices.valid() || !item.visible)
                continue;
            const SkinBind &bind = *item.skin;
            resting.vertexStaging = compute::Buffer{device_, bind.vertices.size_bytes(), compute::Memory::Shared};
            resting.influenceStaging = compute::Buffer{device_, bind.influences.size_bytes(), compute::Memory::Shared};
            resting.vertices = compute::Buffer{device_, bind.vertices.size_bytes(), compute::Memory::Device};
            resting.influences = compute::Buffer{device_, bind.influences.size_bytes(), compute::Memory::Device};
            const auto vertices = resting.vertexStaging.view<types::Vertex>();
            for (std::size_t v = 0; v < bind.vertices.size(); ++v) {
                types::Vertex vertex = bind.vertices[v];
                // A negative alpha is skin cut away under a garment (standard.frag).
                vertex.color = glm::vec4{1.0f, 1.0f, 1.0f, !bind.hidden.empty() && bind.hidden[v] != 0 ? -1.0f : 1.0f};
                vertices[v] = vertex;
            }
            std::memcpy(resting.influenceStaging.mapped(), bind.influences.data(), bind.influences.size_bytes());
            commandBuffer.copyBuffer(resting.vertexStaging.handle(), resting.vertices.handle(),
                                vk::BufferCopy{.size = bind.vertices.size_bytes()});
            commandBuffer.copyBuffer(resting.influenceStaging.handle(), resting.influences.handle(),
                                vk::BufferCopy{.size = bind.influences.size_bytes()});
            resting.uploaded = frameNumber_;
            uploaded = true;
        }
        if (!deformedCopies_.empty())
            commandBuffer.copyBuffer(deformedStaging_[frameIndex].handle(), *ring.buffer, deformedCopies_);
        if (!skinDispatches_.empty()) {
            if (skinCompute_ == nullptr)
                skinCompute_ = std::make_unique<compute::Context>(device_, pipeline_.shaderProvider(), pipeline_.shaderDirectory());
            skinCompute_->beginFrame(frameIndex);
            if (uploaded)
                skinCompute_->barrier(commands, vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite,
                                      vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderRead);
            struct Push {
                uint32_t count, firstMatrix, joints, firstFloat;
            };
            const compute::Kernel &skin = skinCompute_->kernel("compute/skin.comp", 4, sizeof(Push));
            for (const SkinDispatch &one : skinDispatches_) {
                const RestingSkin &resting = restingSkins_.at(one.key);
                skinCompute_->dispatch(commands, skin,
                                       {resting.vertices, resting.influences, skinMatrices_[frameIndex],
                                        compute::BufferRange{*ring.buffer}},
                                       Push{one.count, one.firstMatrix, one.joints, one.firstFloat},
                                       compute::Context::groupsFor(one.count));
            }
        }
        const vk::MemoryBarrier written{.srcAccessMask = vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eTransferWrite,
                                        .dstAccessMask = vk::AccessFlagBits::eVertexAttributeRead};
        commandBuffer.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eTransfer,
                                 vk::PipelineStageFlagBits::eVertexInput, {}, written, {}, {});
    }

    void Renderer::recordStains(vk::raii::CommandBuffer &commandBuffer, const uint32_t frameIndex,
                                const VisualAssets &assets, const RenderFrame &frame) {
        const DeformedVertexRing &ring = skinned();
        std::vector<StainAtlases::Draw> draws;
        std::vector<WoundAtlases::Draw> wounded;
        // One list per draw; the draws' spans point into them.
        std::vector<std::vector<types::MeshPrimitiveData>> parts;
        const auto count = nonSpatialCount(frame.items.size());
        for (std::size_t i = 0; i < count; ++i) {
            const auto index = nonSpatialIndex(i);
            const RenderItem &item = frame.items[index];
            if (item.wounds && item.visible) {
                const glm::mat4 &world = item.worldTransform;
                wounded.push_back({.layer = item.wounds,
                                   .vertexBuffer = assets.mesh(item.mesh).geometry().getVertexBuffer(),
                                   .scale = {glm::length(glm::vec3{world[0]}), glm::length(glm::vec3{world[1]}),
                                             glm::length(glm::vec3{world[2]})}});
            }
            if (item.stainSurface == 0 || item.stainResolution == 0)
                continue;
            StainAtlases::Draw draw{
                .surface = item.stainSurface,
                .resolution = item.stainResolution,
                .absorbency = item.stainAbsorbency,
                .clear = item.stainClear,
                .impacts = item.stainImpacts,
                .meshKey = item.mesh.value,
            };
            // A hidden part keeps its atlas alive without drawing into it
            // (its deformed vertices were not uploaded; the engine keeps its
            // impacts queued until it is drawn again).
            if (item.visible) {
                const auto &mesh = assets.mesh(item.mesh);
                const auto offset = deformedOffset(frameIndex, index);
                const bool deformed = offset != kNoDeformation;
                draw.vertexBuffer = deformed ? *ring.buffer : mesh.geometry().getVertexBuffer();
                draw.vertexOffset = deformed ? offset : 0;
                draw.indexBuffer = mesh.geometry().getIndexBuffer();
                const glm::mat4 &world = item.worldTransform;
                draw.scale = {glm::length(glm::vec3{world[0]}), glm::length(glm::vec3{world[1]}),
                              glm::length(glm::vec3{world[2]})};
            }
            // Every material has a uv0 space of its own: each gets its own
            // atlas, or a stain on one would show on the others too.
            const auto &all = assets.mesh(item.mesh).primitives();
            for (auto primitive = all.begin(); primitive != all.end(); ++primitive) {
                const uint64_t key = stainKey(item.stainSurface, *primitive);
                const auto same = [&](const types::MeshPrimitiveData &other) { return stainKey(item.stainSurface, other) == key; };
                if (std::any_of(all.begin(), primitive, same))
                    continue;
                draw.surface = key;
                if (item.visible) {
                    std::ranges::copy_if(all, std::back_inserter(parts.emplace_back()), same);
                    draw.primitives = parts.back();
                }
                draws.push_back(draw);
            }
        }
        const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - stainClock_).count();
        woundAtlases_->record(*commandBuffer, frameIndex, wounded, now);
        stainAtlases_->record(*commandBuffer, frameIndex, draws, now);
    }

    void Renderer::SceneVisibility::update(const VisualAssets &assets, const RenderFrame &frame) {
        cameraPrepared = false;
        static const bool disabled = [] {
            const auto *option = std::getenv("YORK_SCENE_BVH");
            return option && option[0] == '0';
        }();
        if (disabled) return;
        const auto activePrefix = std::min(frame.indexedScenePrefix, frame.items.size());
        if (frame.spatialRevision == revision && prefix == activePrefix)
            return;
        prefix = activePrefix;
        revision = frame.spatialRevision;
        nodes.clear();
        items.clear();
        uncached.clear();
        if (!revision || prefix < 128) return;
        for (std::size_t i = 0; i < prefix; ++i) {
            const RenderItem &item = frame.items[i];
            if (!item.stableSpatialBounds || item.deforms() || item.stainSurface != 0) {
                uncached.push_back(i);
                continue;
            }
            // Keep all item slots, including currently hidden objects: a
            // visibility/material toggle does not require updating geometry.
            const auto &mesh = assets.mesh(item.mesh);
            const glm::vec3 size = mesh.boundsMax() - mesh.boundsMin();
            if (!(size.x > 0 || size.y > 0 || size.z > 0)) {
                uncached.push_back(i);
                continue;
            }
            const auto &model = item.worldTransform;
            const float scale = std::max({glm::length(glm::vec3(model[0])),
                glm::length(glm::vec3(model[1])), glm::length(glm::vec3(model[2]))});
            const glm::vec3 center = glm::vec3(model * glm::vec4((mesh.boundsMin() + mesh.boundsMax()) * 0.5f, 1.0f));
            const float radius = 0.5f * glm::length(size) * scale;
            if (!std::isfinite(center.x) || !std::isfinite(center.y) || !std::isfinite(center.z) ||
                !std::isfinite(radius)) {
                uncached.push_back(i);
                continue;
            }
            const glm::vec3 padding = glm::vec3{radius} + (glm::abs(center) + radius + 1.0f) * 1e-5f;
            items.push_back({center - padding, center + padding, i});
        }
        if (items.size() >= 128) {
            nodes.reserve(items.size() / 2);
            build(0, items.size());
        }
    }

    std::size_t Renderer::SceneVisibility::build(std::size_t begin, std::size_t end) {
        glm::vec3 lo = items[begin].lo, hi = items[begin].hi;
        for (std::size_t i = begin + 1; i < end; ++i) {
            lo = glm::min(lo, items[i].lo);
            hi = glm::max(hi, items[i].hi);
        }
        const auto node = nodes.size();
        nodes.push_back({lo, hi, begin, end});
        if (end - begin > 8) {
            const glm::vec3 size = hi - lo;
            const int axis = size.x >= size.y && size.x >= size.z ? 0 : size.y >= size.z ? 1 : 2;
            const auto mid = begin + (end - begin) / 2;
            std::nth_element(items.begin() + begin, items.begin() + mid, items.begin() + end,
                [axis](const Item &a, const Item &b) {
                    const double x = static_cast<double>(a.lo[axis]) + a.hi[axis];
                    const double y = static_cast<double>(b.lo[axis]) + b.hi[axis];
                    return x == y ? a.index < b.index : x < y;
                });
            const auto left = build(begin, mid);
            const auto right = build(mid, end);
            nodes[node].left = left;
            nodes[node].right = right;
        }
        return node;
    }

    void Renderer::SceneVisibility::query(std::size_t index, const glm::mat4 &clip,
                                           std::vector<std::size_t> &out) const {
        const auto &n = nodes[index];
        const glm::vec3 center = (n.lo + n.hi) * 0.5f;
        const glm::vec3 extent = (n.hi - n.lo) * 0.5f;
        const glm::vec4 p = clip * glm::vec4{center, 1.0f};
        const glm::vec4 r = glm::abs(clip[0]) * extent.x +
                            glm::abs(clip[1]) * extent.y + glm::abs(clip[2]) * extent.z;
        // Use independent clip x/y/z/w intervals, the same conservative
        // convention as the per-object reference. In particular, no camera
        // visibility is allowed to affect a shadow caster's eligibility.
        if (p.x + r.x < -p.w - r.w || p.x - r.x > p.w + r.w ||
            p.y + r.y < -p.w - r.w || p.y - r.y > p.w + r.w ||
            p.z + r.z < 0 || p.z - r.z > p.w + r.w)
            return;
        if (n.left) {
            query(n.left, clip, out);
            query(n.right, clip, out);
        } else {
            for (std::size_t i = n.begin; i < n.end; ++i)
                out.push_back(items[i].index);
        }
    }

    void Renderer::SceneVisibility::select(const glm::mat4 &clip, std::size_t frameItems,
                                            std::vector<std::size_t> &out) const {
        out.clear();
        query(0, clip, out);
        out.insert(out.end(), uncached.begin(), uncached.end());
        // Preserve alpha-blended order and reproducible draw order.
        std::sort(out.begin(), out.end());
        for (std::size_t i = prefix; i < frameItems; ++i) out.push_back(i);
    }

    namespace {
        // Scenery whose lamp shadow can be kept from frame to frame. Without
        // a spatial revision nothing says when it moves, so nothing is kept.
        bool castsFixedShadow(const RenderFrame &frame, const RenderItem &item) {
            return frame.spatialRevision != 0 && item.stableSpatialBounds && !item.deforms();
        }

        // What moves, as a world sphere. A skinned item's vertices are this
        // frame's own: a few hundred bound it well enough with some slack.
        glm::vec4 movingSphere(const VisualAssets &assets, const RenderItem &item) {
            glm::vec3 lo{0.0f}, hi{0.0f};
            float slack = 0.0f;
            if (item.skin != nullptr) {
                const glm::mat4 &at = item.worldTransform;
                return {glm::vec3{at * glm::vec4{glm::vec3{item.skinBounds}, 1.0f}},
                        item.skinBounds.w * std::max({glm::length(glm::vec3{at[0]}), glm::length(glm::vec3{at[1]}),
                                                      glm::length(glm::vec3{at[2]})})};
            }
            if (const auto &vertices = item.deformedVertices; !vertices.empty()) {
                lo = hi = vertices.front().position;
                const std::size_t step = std::clamp<std::size_t>(vertices.size() / 256, 1, 32);
                for (std::size_t v = 0; v < vertices.size(); v += step) {
                    lo = glm::min(lo, vertices[v].position);
                    hi = glm::max(hi, vertices[v].position);
                }
                slack = 0.1f;
            } else {
                const auto &mesh = assets.mesh(item.mesh);
                lo = mesh.boundsMin();
                hi = mesh.boundsMax();
            }
            const glm::mat4 &world = item.worldTransform;
            const float scale = std::max({glm::length(glm::vec3{world[0]}), glm::length(glm::vec3{world[1]}),
                                          glm::length(glm::vec3{world[2]})});
            return {glm::vec3{world * glm::vec4{(lo + hi) * 0.5f, 1.0f}}, 0.5f * glm::length(hi - lo) * scale + slack};
        }

        // Bit per frame light that cannot reach anything in `sphere`, by its
        // range or its cone. standard.frag then does not even look at it.
        uint32_t lightsOutOfReach(const RenderFrame &frame, const glm::vec4 &sphere) {
            uint32_t none = 0;
            const glm::vec3 centre{sphere};
            for (std::size_t i = 0; i < std::min<std::size_t>(frame.lights.size(), types::kMaxFrameLights); ++i) {
                const types::Light &light = frame.lights[i];
                if (light.type == types::LightType::Directional)
                    continue;
                const glm::vec3 to = centre - light.position;
                const float distance = glm::length(to);
                bool reaches = light.intensity > 0.0f && (light.range <= 0.0f || distance < light.range + sphere.w);
                if (reaches && light.type == types::LightType::Spot && distance > sphere.w &&
                    glm::length(light.spotDirection) > 1.0e-6f) {
                    // Outside the cone by more than the sphere's own angle.
                    const float angle = std::acos(std::clamp(
                        glm::dot(to / distance, glm::normalize(light.spotDirection)), -1.0f, 1.0f));
                    reaches = angle - std::asin(std::min(sphere.w / distance, 1.0f)) <
                              std::acos(std::clamp(light.outerConeCos, -1.0f, 1.0f)) + 0.01f;
                }
                none |= reaches ? 0u : 1u << i;
            }
            return none;
        }
    }

    void Renderer::drawSceneObjects(vk::raii::CommandBuffer &commandBuffer,
                                    const uint32_t frameIndex,
                                    const VisualAssets &assets,
                                    const RenderFrame &frame,
                                    const vk::PipelineLayout &pipelineLayout,
                                    const bool bindMaterials,
                                    const bool transparentPass,
                                    const bool shadowPass,
                                    const RenderPipeline &pipeline,
                                    const glm::mat4 &shadowViewProj, const Casters casters,
                                    const Surfaces surfaces, const float shadowTexel) const {
        const DeformedVertexRing &ring = skinned();
        // Mesh LOD: how many pixels one unit spans at one unit from the
        // camera, and where the camera is. Shadow cascades use the main
        // camera's levels too, so a shadow never outdetails its caster.
        static const float forcedError = [] {
            const char *env = std::getenv("YORK_LOD_PIXEL_ERROR");
            return env != nullptr ? std::strtof(env, nullptr) : 0.0f;
        }();
        const float lodPixelError = forcedError > 0.0f ? forcedError : lodPixelError_;
        const glm::vec3 cameraPosition{glm::inverse(frame.camera.view)[3]};
        const float viewportHeight = viewportExtent_ && viewportExtent_->height > 0
            ? static_cast<float>(viewportExtent_->height)
            : static_cast<float>(sceneExtentFor(swapchain_.getExtent()).height);
        const float pxPerUnitAtOne = std::abs(viewportHeight * 0.5f * frame.camera.projection[1][1]);
        // One clip volume to cull this pass against: the shadow cascade's for
        // the shadow pass, the camera's otherwise. A static item whose world
        // bounding sphere cannot touch it contributes nothing and is skipped
        // whole (no buffer binds, no draw), which also spares its vertices.
        const glm::mat4 cullViewProj = shadowPass ? shadowViewProj
                                                  : frame.projectionUnjittered * frame.camera.view;
        // The scene program and material set are bound once and rebound only
        // when they change: within one pass every drawn primitive wants the
        // same pipeline, and runs of one material share a descriptor set, so
        // this collapses a bind-per-primitive into a handful of binds.
        vk::Pipeline boundPipeline{};
        vk::DescriptorSet boundMaterial{};
        vk::DescriptorSet boundStain{};
        vk::DescriptorSet boundWound{};
        const std::vector<std::size_t> *visible = nullptr;
        if (!sceneVisibility_.nodes.empty()) {
            if (shadowPass) {
                sceneVisibility_.select(cullViewProj, frame.items.size(), sceneVisibility_.shadow);
                visible = &sceneVisibility_.shadow;
            } else {
                if (!sceneVisibility_.cameraPrepared) {
                    sceneVisibility_.select(cullViewProj, frame.items.size(), sceneVisibility_.camera);
                    sceneVisibility_.cameraPrepared = true;
                }
                visible = &sceneVisibility_.camera;
            }
        }
        // Nearest first, so what they cover is thrown out by its depth before
        // it is shaded. A tile-based GPU does that in any order. In steps of
        // two metres, for the order to hold still while the camera moves.
        static const bool nearFirst = [this] {
            const char *forced = std::getenv("YORK_NEAR_FIRST");
            return forced != nullptr ? forced[0] != '0' : !describeGpu(device_).tiled;
        }();
        if (nearFirst && !shadowPass && !transparentPass && surfaces == Surfaces::Solid) {
            nearFirst_.clear();
            const auto count = visible ? visible->size() : frame.items.size();
            for (std::size_t i = 0; i < count; ++i) {
                const std::size_t index = visible ? (*visible)[i] : i;
                const RenderItem &item = frame.items[index];
                const auto &mesh = assets.mesh(item.mesh);
                // To the nearest point of its box, in its own space: a long
                // wall is as near as its near end.
                const glm::mat4 &world = item.worldTransform;
                const glm::vec3 local{glm::inverse(world) * glm::vec4{cameraPosition, 1.0f}};
                const glm::vec3 nearest = !item.deforms()
                    ? glm::vec3{world * glm::vec4{glm::clamp(local, mesh.boundsMin(), mesh.boundsMax()), 1.0f}}
                    : glm::vec3{movingSphere(assets, item)};
                const float step = std::min(glm::distance(nearest, cameraPosition) * 0.5f, 60000.0f);
                nearFirst_.emplace_back(step >= 0.0f ? static_cast<uint32_t>(step) : 0u, index);
            }
            std::ranges::sort(nearFirst_);
            nearFirstItems_.clear();
            for (const auto &[step, index] : nearFirst_)
                nearFirstItems_.push_back(index);
            visible = &nearFirstItems_;
        }
        // Even so most pixels were shaded twice and more (2.4 times on the
        // measured scene): draw the depth of it all first, which costs next to
        // nothing, then shade only what is in sight.
        static const bool depthFirstAllowed = [] {
            const char *forced = std::getenv("YORK_DEPTH_FIRST");
            return forced == nullptr || forced[0] != '0';
        }();
        const bool depthFirst = depthFirstAllowed && nearFirst && !shadowPass && !transparentPass && bindMaterials &&
                                surfaces == Surfaces::Solid && pipeline.getDepthFirstPipeline();
        if (depthFirst) {
            laterDraws_.clear();
            laterObjects_.clear();
            boundPipeline = pipeline.getDepthFirstPipeline();
            commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, boundPipeline);
        }
        const auto candidateCount = visible ? visible->size() : frame.items.size();
        for (std::size_t index = 0; index < candidateCount; ++index) {
            const auto itemIndex = visible ? (*visible)[index] : index;
            const RenderItem &item = frame.items[itemIndex];
            if (!item.visible)
                continue;
            if (casters != Casters::All) {
                const bool fixed = castsFixedShadow(frame, item) || (transparentPass && item.deforms());
                if ((casters == Casters::Fixed) != fixed)
                    continue;
            }

            const auto &mesh = assets.mesh(item.mesh);
            const auto &geometry = mesh.geometry();
            // A skinned item draws this frame's deformed copy; the mesh's own
            // indices still apply because the vertex order is the same.
            const auto deformation = deformedOffset(frameIndex, itemIndex);
            const bool deformed = deformation != kNoDeformation;
            const bool cutAway = deformed && std::ranges::find(ring.cutAway, deformation) != ring.cutAway.end();

            // World bounding sphere, shared by the frustum cull and the LOD
            // pick. A skinned item's comes from its deformed vertices; an
            // item with no bounds (degenerate mesh) is kept.
            const glm::mat4 &worldMatrix = item.worldTransform;
            const glm::vec3 boundsSize = mesh.boundsMax() - mesh.boundsMin();
            const bool hasBounds = boundsSize.x > 0.0f || boundsSize.y > 0.0f || boundsSize.z > 0.0f;
            const float boundScale = std::max({glm::length(glm::vec3(worldMatrix[0])),
                                               glm::length(glm::vec3(worldMatrix[1])),
                                               glm::length(glm::vec3(worldMatrix[2]))});
            const glm::vec4 bound = item.deforms()
                ? movingSphere(assets, item)
                : glm::vec4{glm::vec3(worldMatrix * glm::vec4((mesh.boundsMin() + mesh.boundsMax()) * 0.5f, 1.0f)),
                            0.5f * glm::length(boundsSize) * boundScale};
            const glm::vec3 boundCenter{bound};
            const float boundRadius = bound.w;
            const bool bounded = hasBounds || item.deforms();
            if (bounded && !sphereInClip(cullViewProj, bound))
                continue;

            const vk::Buffer vertexBuffer = deformed ? *ring.buffer : geometry.getVertexBuffer();
            const vk::DeviceSize vertexOffset = deformed ? deformation : 0;
            commandBuffer.bindVertexBuffers(0, vertexBuffer, vertexOffset);
            commandBuffer.bindIndexBuffer(
                geometry.getIndexBuffer(), 0, vk::IndexType::eUint32);
            if (shadowPass) {
                // Straight to the cascade's clip space.
                const glm::mat4 clip = shadowViewProj * item.worldTransform;
                commandBuffer.pushConstants(
                    pipelineLayout,
                    vk::ShaderStageFlagBits::eVertex,
                    0,
                    sizeof(clip),
                    &clip);
            } else {
                const ObjectConstants constants{item.worldTransform, item.color,
                            {item.roughnessOverride, item.stainAbsorbency,
                             // Bit 0 open water, then the lights it need not ask.
                             static_cast<float>((item.waterSurface ? 1u : 0u) |
                                                (bounded ? lightsOutOfReach(frame, bound) << 1 : 0u)),
                             // Scenery that stays put: rain may lie on it.
                             item.stableSpatialBounds ? 1.0f : 0.0f}};
                commandBuffer.pushConstants(
                    pipelineLayout,
                    vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                    0,
                    sizeof(constants),
                    &constants);
                if (depthFirst)
                    laterObjects_.push_back({vertexBuffer, geometry.getIndexBuffer(), vertexOffset, constants});
            }

            // A deformed (skinned) item always draws its full-detail indices.
            const std::vector<types::MeshPrimitiveData> *primitives = &mesh.primitives();
            // A kept shadow outlives the camera position it was drawn from:
            // full detail.
            if (!deformed && hasBounds && !mesh.lods().empty() && casters != Casters::Fixed) {
                // Nearest point of the object, so a big mesh you stand beside
                // keeps its detail.
                const float distance = std::max(0.1f, glm::length(boundCenter - cameraPosition) - boundRadius);
                primitives = &mesh.primitivesFor(boundScale, distance, pxPerUnitAtOne, lodPixelError);
            } else if (!deformed && hasBounds && shadowTexel > 0.0f) {
                // Unless the shadow map could not show the difference anyway.
                primitives = &mesh.primitivesFor(boundScale, 1.0f, 1.0f, shadowTexel * 0.5f);
            }
            const auto *simple = shadowPass && deformed ? mesh.shadowPrimitives() : nullptr;
            for (const auto &primitive : *primitives) {
                const types::MeshPrimitiveData *range = &primitive;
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
                    const bool solid = (!cutAway || shadowPass) && (!materialId ||
                        assets.material(*materialId).alphaMode == types::MaterialAlphaMode::Opaque);
                    if (surfaces != Surfaces::All && solid != (surfaces == Surfaces::Solid))
                        continue;
                    vk::DescriptorSet woundSet, stainSet;
                    if (!shadowPass) {
                        // Deformed items draw the full-detail primitives, in the
                        // order the layer's surfaces have.
                        const auto order = static_cast<uint32_t>(&primitive - primitives->data());
                        woundSet = item.wounds
                            ? woundAtlases_->sampleSet(item.wounds->surface, order) : woundAtlases_->defaultSampleSet();
                        stainSet = item.stainSurface == 0 ? stainAtlases_->defaultSampleSet()
                            : stainAtlases_->sampleSet(stainKey(item.stainSurface, primitive));
                    }
                    const auto materialPipeline = [&] {
                        RenderPipeline::SolidVariant variant = materialId
                            ? assets.materialVariant(*materialId)
                            : RenderPipeline::SolidVariant{.maps = 0, .relief = false};
                        variant.marked = woundSet != woundAtlases_->defaultSampleSet() ||
                                         stainSet != stainAtlases_->defaultSampleSet();
                        variant.lite = lite_;
                        variant.colourOnly = frame.post.ambientOcclusion <= 0.0f && frame.post.reflections <= 0.0f;
                        variant.cut = !solid && !isTransparent;
                        variant.blended = isTransparent;
                        return pipeline.getMaterialPipeline(variant);
                    };
                    const vk::Pipeline wantedPipeline = shadowPass
                        ? solid ? *pipeline.getSolidShadowPipeline() : *pipeline.getShadowPipeline()
                        : materialPipeline();
                    if (depthFirst) {
                        commandBuffer.drawIndexed(range->indexCount, 1, range->firstIndex, 0, 0);
                        laterDraws_.push_back({wantedPipeline, materialSet, woundSet, stainSet,
                                               static_cast<uint32_t>(laterObjects_.size() - 1),
                                               range->indexCount, range->firstIndex});
                        gTriangles.scene += range->indexCount / 3;
                        continue;
                    }
                    if (wantedPipeline != boundPipeline) {
                        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, wantedPipeline);
                        boundPipeline = wantedPipeline;
                    }
                    if (shadowPass && solid && simple != nullptr)
                        range = &(*simple)[static_cast<std::size_t>(&primitive - primitives->data())];
                    if (materialSet != boundMaterial && !(shadowPass && solid)) {
                        commandBuffer.bindDescriptorSets(
                            vk::PipelineBindPoint::eGraphics, pipelineLayout, 1, std::array{materialSet}, {});
                        boundMaterial = materialSet;
                    }
                    if (!shadowPass) {
                        if (woundSet != boundWound) {
                            commandBuffer.bindDescriptorSets(
                                vk::PipelineBindPoint::eGraphics, pipelineLayout, 3, std::array{woundSet}, {});
                            boundWound = woundSet;
                        }
                        if (stainSet != boundStain) {
                            commandBuffer.bindDescriptorSets(
                                vk::PipelineBindPoint::eGraphics, pipelineLayout, 2, std::array{stainSet}, {});
                            boundStain = stainSet;
                        }
                    }
                } else {
                    const vk::Pipeline wantedPipeline = *pipeline.getShadowPipeline();
                    if (wantedPipeline != boundPipeline) {
                        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, wantedPipeline);
                        boundPipeline = wantedPipeline;
                    }
                }

                commandBuffer.drawIndexed(
                    range->indexCount,
                    1,
                    range->firstIndex,
                    0,
                    0);
                (!shadowPass ? gTriangles.scene : casters == Casters::Fixed ? gTriangles.kept : gTriangles.shadow) +=
                    range->indexCount / 3;
            }
        }
        if (!depthFirst)
            return;
        uint32_t boundObject = ~0u;
        const auto bindSet = [&](const uint32_t slot, vk::DescriptorSet &bound, const vk::DescriptorSet wanted) {
            if (bound == wanted)
                return;
            commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipelineLayout, slot, std::array{wanted}, {});
            bound = wanted;
        };
        for (const LaterDraw &draw : laterDraws_) {
            if (draw.object != boundObject) {
                const LaterObject &object = laterObjects_[draw.object];
                commandBuffer.bindVertexBuffers(0, object.vertices, object.vertexOffset);
                commandBuffer.bindIndexBuffer(object.indices, 0, vk::IndexType::eUint32);
                commandBuffer.pushConstants<ObjectConstants>(
                    pipelineLayout, vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment, 0,
                    object.constants);
                boundObject = draw.object;
            }
            if (draw.pipeline != boundPipeline) {
                commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, draw.pipeline);
                boundPipeline = draw.pipeline;
            }
            bindSet(1, boundMaterial, draw.material);
            bindSet(2, boundStain, draw.stain);
            bindSet(3, boundWound, draw.wound);
            commandBuffer.drawIndexed(draw.indexCount, 1, draw.firstIndex, 0, 0);
        }
    }

    void Renderer::recordVelocity(vk::raii::CommandBuffer &commandBuffer, const uint32_t frameIndex,
                                  const VisualAssets &assets, const RenderFrame &frame,
                                  const DepthBuffer &depthBuffer, const vk::Extent2D extent) {
        postProcess_->setPartsMoved(false);
        if (frame.post.motionBlur <= 0.0f && frame.post.antiAliasing != AntiAliasing::TAA) {
            previousPartsViewProj_.reset();
            // FXAA's shader names it without reading it.
            transitionImageLayout(commandBuffer, postProcess_->velocityImage(frameIndex), vk::ImageAspectFlagBits::eColor,
                                  vk::ImageLayout::eUndefined, vk::ImageLayout::eShaderReadOnlyOptimal,
                                  vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eNone,
                                  vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead);
            return;
        }
        transitionImageLayout(commandBuffer, postProcess_->velocityImage(frameIndex), vk::ImageAspectFlagBits::eColor,
                              vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal,
                              vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eNone,
                              vk::PipelineStageFlagBits::eColorAttachmentOutput,
                              vk::AccessFlagBits::eColorAttachmentWrite);
        // Far above any real motion: nothing moved here but the camera.
        constexpr float kStill = 1000.0f;
        const vk::RenderingAttachmentInfo colour{
            .imageView = postProcess_->velocityView(frameIndex),
            .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .loadOp = vk::AttachmentLoadOp::eClear, .storeOp = vk::AttachmentStoreOp::eStore,
            .clearValue = {.color = {.float32 = std::array<float, 4>{kStill, kStill, 0.0f, 0.0f}}}};
        const vk::RenderingAttachmentInfo depth{
            .imageView = depthBuffer.view(), .imageLayout = vk::ImageLayout::eDepthStencilReadOnlyOptimal,
            .loadOp = vk::AttachmentLoadOp::eLoad, .storeOp = vk::AttachmentStoreOp::eNone};
        commandBuffer.beginRendering(vk::RenderingInfo{
            .renderArea = {{0, 0}, extent}, .layerCount = 1, .colorAttachmentCount = 1,
            .pColorAttachments = &colour, .pDepthAttachment = &depth});
        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *pipeline_.getVelocityPipeline());
        commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *pipeline_.getVelocityPipelineLayout(), 0,
                                         *descriptorSets_[frameIndex], {});
        commandBuffer.setViewport(0, vk::Viewport(0.0f, static_cast<float>(extent.height),
                                                  static_cast<float>(extent.width),
                                                  -static_cast<float>(extent.height), 0.0f, 1.0f));
        commandBuffer.setScissor(0, vk::Rect2D{{0, 0}, extent});

        const glm::mat4 viewProj = frame.projectionUnjittered * frame.camera.view;
        parts_.clear();
        bool moved = false;
        const auto count = nonSpatialCount(frame.items.size());
        for (std::size_t i = 0; i < count; ++i) {
            const std::size_t index = nonSpatialIndex(i);
            const RenderItem &item = frame.items[index];
            if (!item.visible || item.motionKey == 0)
                continue;
            const PartMotion now{item.worldTransform, item.mesh, deformedOffset(frameIndex, index),
                                 item.ownVertices()};
            parts_[item.motionKey] = now;
            const auto found = previousParts_.find(item.motionKey);
            if (!previousPartsViewProj_ || found == previousParts_.end())
                continue;
            const PartMotion &before = found->second;
            const bool deforms = now.offset != kNoDeformation;
            if (before.mesh != now.mesh || deforms != (before.offset != kNoDeformation) ||
                before.vertices != now.vertices || (!deforms && before.world == now.world))
                continue;
            const auto &mesh = assets.mesh(item.mesh);
            const auto &geometry = mesh.geometry();
            const vk::Buffer current = deforms ? *skinned().buffer : geometry.getVertexBuffer();
            const vk::Buffer previous = deforms ? *skinnedBefore().buffer : geometry.getVertexBuffer();
            commandBuffer.bindVertexBuffers(0, {current, previous},
                                            {deforms ? now.offset : 0, deforms ? before.offset : 0});
            commandBuffer.bindIndexBuffer(geometry.getIndexBuffer(), 0, vk::IndexType::eUint32);
            const std::array matrices{viewProj * now.world, *previousPartsViewProj_ * before.world};
            commandBuffer.pushConstants<glm::mat4>(*pipeline_.getVelocityPipelineLayout(),
                                                   vk::ShaderStageFlagBits::eVertex, 0, matrices);
            for (const auto &primitive : mesh.primitives())
                commandBuffer.drawIndexed(primitive.indexCount, 1, primitive.firstIndex, 0, 0);
            moved = true;
        }
        commandBuffer.endRendering();
        transitionImageLayout(commandBuffer, postProcess_->velocityImage(frameIndex), vk::ImageAspectFlagBits::eColor,
                              vk::ImageLayout::eColorAttachmentOptimal, vk::ImageLayout::eShaderReadOnlyOptimal,
                              vk::PipelineStageFlagBits::eColorAttachmentOutput,
                              vk::AccessFlagBits::eColorAttachmentWrite, vk::PipelineStageFlagBits::eFragmentShader,
                              vk::AccessFlagBits::eShaderRead);
        std::swap(previousParts_, parts_);
        previousPartsViewProj_ = viewProj;
        postProcess_->setPartsMoved(moved);
    }

    void Renderer::createProbeTexture(const glm::uvec3 size) {
        // The frame before may still read the old one, and its set.
        device_.getDevice().waitIdle();
        probes_ = {};
        probes_.size = size;
        constexpr vk::Format format = vk::Format::eR16G16B16A16Sfloat;
        probes_.image = device_.getDevice().createImage(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e3D, .format = format, .extent = {size.x, size.y, size.z * 3},
            .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
            .sharingMode = vk::SharingMode::eExclusive, .initialLayout = vk::ImageLayout::eUndefined});
        const vk::MemoryRequirements needs = probes_.image.getMemoryRequirements();
        probes_.memory = device_.getDevice().allocateMemory(vk::MemoryAllocateInfo{
            .allocationSize = needs.size,
            .memoryTypeIndex = util::vulkan::findMemoryType(device_, needs.memoryTypeBits,
                                                            vk::MemoryPropertyFlagBits::eDeviceLocal)});
        probes_.image.bindMemory(*probes_.memory, 0);
        probes_.view = device_.getDevice().createImageView(vk::ImageViewCreateInfo{
            .image = *probes_.image, .viewType = vk::ImageViewType::e3D, .format = format,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}});
        const vk::DeviceSize bytes = vk::DeviceSize{size.x} * size.y * size.z * 3 * sizeof(uint64_t);
        auto staging = util::vulkan::createBuffer(
            device_, bytes * maxFramesInFlight, vk::BufferUsageFlagBits::eTransferSrc,
            vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
        probes_.stagingMemory = std::move(staging.memory);
        probes_.staging = std::move(staging.buffer);
        probes_.mapped = probes_.stagingMemory.mapMemory(0, bytes * maxFramesInFlight);
        if (!*probeSampler_)
            probeSampler_ = device_.getDevice().createSampler(vk::SamplerCreateInfo{
                .magFilter = vk::Filter::eLinear, .minFilter = vk::Filter::eLinear,
                .addressModeU = vk::SamplerAddressMode::eClampToEdge,
                .addressModeV = vk::SamplerAddressMode::eClampToEdge,
                .addressModeW = vk::SamplerAddressMode::eClampToEdge, .maxAnisotropy = 1.0f});
        const vk::DescriptorImageInfo info{*probeSampler_, *probes_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        for (const auto &set : descriptorSets_)
            device_.getDevice().updateDescriptorSets(vk::WriteDescriptorSet{
                .dstSet = *set, .dstBinding = 5, .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &info}, {});
    }

    void Renderer::recordLightProbes(vk::raii::CommandBuffer &commandBuffer, const RenderFrame &frame) {
        const ProbeVolume *volume = frame.sky.probes.get();
        std::vector<glm::vec3> weights;
        if (volume != nullptr) {
            weights.assign(volume->lamps.size(), glm::vec3{0.0f});
            for (std::size_t i = 0; i < weights.size(); ++i)
                for (const types::Light &light : frame.lights)
                    if (light.type != types::LightType::Directional &&
                        glm::distance(light.position, volume->lamps[i].position) < 0.1f) {
                        weights[i] = light.color * light.intensity;
                        break;
                    }
        }
        if (probes_.written && frame.sky.probes == probeVolume_ && weights == probeWeights_)
            return;
        const std::size_t count = std::size_t{probes_.size.x} * probes_.size.y * probes_.size.z;
        // Each frame slot has its own part: the other may still be copying.
        const std::size_t part = count * 3 * currentFrame_;
        auto *texels = static_cast<uint64_t *>(probes_.mapped) + part;
        if (volume == nullptr) {
            std::fill_n(texels, count * 3, uint64_t{0});
        } else {
            std::vector<std::array<glm::vec4, 3>> sum(count, {glm::vec4{0.0f}, glm::vec4{0.0f}, glm::vec4{0.0f}});
            for (std::size_t lamp = 0; lamp < weights.size(); ++lamp) {
                if (weights[lamp] == glm::vec3{0.0f})
                    continue;
                const auto &probes = volume->lamps[lamp].probes;
                for (std::size_t i = 0; i < count; ++i)
                    for (int c = 0; c < 3; ++c)
                        sum[i][c] += probes[i][c] * weights[lamp][c];
            }
            for (std::size_t i = 0; i < count; ++i)
                for (std::size_t c = 0; c < 3; ++c)
                    texels[c * count + i] = glm::packHalf4x16(sum[i][c]);
        }
        const auto colour = vk::ImageAspectFlagBits::eColor;
        transitionImageLayout(commandBuffer, *probes_.image, colour, vk::ImageLayout::eUndefined,
                              vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits::eFragmentShader,
                              vk::AccessFlagBits::eNone, vk::PipelineStageFlagBits::eTransfer,
                              vk::AccessFlagBits::eTransferWrite);
        commandBuffer.copyBufferToImage(*probes_.staging, *probes_.image, vk::ImageLayout::eTransferDstOptimal,
            vk::BufferImageCopy{.bufferOffset = part * sizeof(uint64_t), .imageSubresource = {colour, 0, 0, 1},
                                .imageExtent = {probes_.size.x, probes_.size.y, probes_.size.z * 3}});
        transitionImageLayout(commandBuffer, *probes_.image, colour, vk::ImageLayout::eTransferDstOptimal,
                              vk::ImageLayout::eShaderReadOnlyOptimal, vk::PipelineStageFlagBits::eTransfer,
                              vk::AccessFlagBits::eTransferWrite, vk::PipelineStageFlagBits::eFragmentShader,
                              vk::AccessFlagBits::eShaderRead);
        probes_.written = true;
        probeVolume_ = frame.sky.probes;
        probeWeights_ = std::move(weights);
    }

    void Renderer::createLampShadowResources() {
        lampFixed_ = std::make_unique<ShadowMap>(device_, pipeline_.getDepthFormat(), lampAtlasSize_);
        lampLive_ = std::make_unique<ShadowMap>(device_, pipeline_.getDepthFormat(), lampAtlasSize_);
        lampAtlasReady_ = false;
    }

    void Renderer::findMovers(const VisualAssets &assets, const RenderFrame &frame) {
        movers_.clear();
        const auto count = nonSpatialCount(frame.items.size());
        for (std::size_t i = 0; i < count; ++i) {
            const RenderItem &item = frame.items[nonSpatialIndex(i)];
            if (!item.visible || castsFixedShadow(frame, item))
                continue;
            movers_.push_back(movingSphere(assets, item));
        }
    }

    void Renderer::recordKeptCascades(vk::raii::CommandBuffer &commandBuffer, const uint32_t frameIndex,
                                      const VisualAssets &assets, const RenderFrame &frame) {
        constexpr vk::ImageAspectFlags aspect = vk::ImageAspectFlagBits::eDepth;
        constexpr auto readLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
        constexpr auto drawLayout = vk::ImageLayout::eDepthStencilAttachmentOptimal;
        constexpr auto sourceLayout = vk::ImageLayout::eTransferSrcOptimal;
        constexpr auto fragment = vk::PipelineStageFlagBits::eFragmentShader;
        constexpr auto transfer = vk::PipelineStageFlagBits::eTransfer;
        const vk::PipelineStageFlags tests =
            vk::PipelineStageFlagBits::eEarlyFragmentTests | vk::PipelineStageFlagBits::eLateFragmentTests;
        const vk::AccessFlags depthAccess =
            vk::AccessFlagBits::eDepthStencilAttachmentRead | vk::AccessFlagBits::eDepthStencilAttachmentWrite;
        if (cascadeFixed_ == nullptr || cascadeFixed_->extent() != shadowMap_->extent()) {
            device_.getDevice().waitIdle();
            cascadeFixed_ = std::make_unique<ShadowMap>(device_, pipeline_.getDepthFormat(), shadowMap_->extent().width);
            transitionImageLayout(commandBuffer, cascadeFixed_->image(), aspect, vk::ImageLayout::eUndefined, sourceLayout,
                                  vk::PipelineStageFlagBits::eTopOfPipe, vk::AccessFlagBits::eNone,
                                  transfer, vk::AccessFlagBits::eTransferRead);
        }
        const uint32_t half = shadowMap_->extent().width / 2;
        const auto quadrant = [half](const uint32_t cascade) {
            return vk::Rect2D{{static_cast<int32_t>((cascade % 2) * half), static_cast<int32_t>((cascade / 2) * half)},
                              {half, half}};
        };
        const auto draw = [&](const ShadowMap &atlas, const uint32_t cascade, const Casters casters) {
            const vk::Rect2D rect = quadrant(cascade);
            vk::RenderingAttachmentInfo depth;
            depth.imageView = atlas.view();
            depth.imageLayout = drawLayout;
            // The render area is this quadrant only: the others stay.
            depth.loadOp = casters == Casters::Fixed ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad;
            depth.storeOp = vk::AttachmentStoreOp::eStore;
            depth.clearValue = {.depthStencil = {.depth = 1.0f, .stencil = 0}};
            commandBuffer.beginRendering(RenderPipeline::depthOnlyRendering(rect, depth));
            commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline_.getShadowPipeline());
            commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *pipeline_.getShadowPipelineLayout(), 0,
                                             *descriptorSets_[frameIndex], {});
            const auto edge = static_cast<float>(half);
            commandBuffer.setViewport(0, vk::Viewport(static_cast<float>(rect.offset.x),
                                                      static_cast<float>(rect.offset.y) + edge, edge, -edge, 0.0f, 1.0f));
            commandBuffer.setScissor(0, rect);
            drawSceneObjects(commandBuffer, frameIndex, assets, frame, *pipeline_.getShadowPipelineLayout(), true, false,
                             true, pipeline_, cascadeViewProj_[cascade], casters, Surfaces::All,
                             cascadeCache_[cascade].params.x);
            if (casters == Casters::Moving && cascade < 2) {
                const auto light = std::ranges::find_if(frame.lights, [](const types::Light &candidate) {
                    return candidate.type == types::LightType::Directional && candidate.castsShadows;
                });
                const glm::vec3 toward = glm::length(light->directionToLight) > 1.0e-6f
                    ? glm::normalize(light->directionToLight) : glm::vec3{0.0f, 1.0f, 0.0f};
                fluidRenderer_->recordShadows(commandBuffer, frameIndex, frame, *descriptorSets_[frameIndex],
                                              cascadeViewProj_[cascade], toward);
            }
            commandBuffer.endRendering();
        };

        std::vector<vk::ImageCopy> regions;
        bool anyFixed = false;
        for (uint32_t cascade = 0; cascade < 4; ++cascade) {
            anyFixed |= cascadeFixedDue_[cascade];
            if (!cascadeDue_[cascade])
                continue;
            const vk::Rect2D rect = quadrant(cascade);
            const vk::Offset3D at{rect.offset.x, rect.offset.y, 0};
            regions.push_back({.srcSubresource = {aspect, 0, 0, 1}, .srcOffset = at,
                               .dstSubresource = {aspect, 0, 0, 1}, .dstOffset = at, .extent = {half, half, 1}});
        }
        if (regions.empty())
            return;
        if (anyFixed) {
            transitionImageLayout(commandBuffer, cascadeFixed_->image(), aspect, sourceLayout, drawLayout, transfer,
                                  vk::AccessFlagBits::eNone, tests, depthAccess);
            for (uint32_t cascade = 0; cascade < 4; ++cascade)
                if (std::exchange(cascadeFixedDue_[cascade], false))
                    draw(*cascadeFixed_, cascade, Casters::Fixed);
            transitionImageLayout(commandBuffer, cascadeFixed_->image(), aspect, drawLayout, sourceLayout, tests,
                                  vk::AccessFlagBits::eDepthStencilAttachmentWrite, transfer,
                                  vk::AccessFlagBits::eTransferRead);
        }
        transitionImageLayout(commandBuffer, shadowMap_->image(), aspect,
                              shadowReadLayoutValid_ ? readLayout : vk::ImageLayout::eUndefined,
                              vk::ImageLayout::eTransferDstOptimal, fragment, vk::AccessFlagBits::eNone, transfer,
                              vk::AccessFlagBits::eTransferWrite);
        commandBuffer.copyImage(cascadeFixed_->image(), sourceLayout, shadowMap_->image(),
                                vk::ImageLayout::eTransferDstOptimal, regions);
        transitionImageLayout(commandBuffer, shadowMap_->image(), aspect, vk::ImageLayout::eTransferDstOptimal,
                              drawLayout, transfer, vk::AccessFlagBits::eTransferWrite, tests, depthAccess);
        for (uint32_t cascade = 0; cascade < 4; ++cascade)
            if (cascadeDue_[cascade] && (cascade < 2 || std::ranges::any_of(movers_, [&](const glm::vec4 &sphere) {
                    return sphereInClip(cascadeViewProj_[cascade], sphere);
                })))
                draw(*shadowMap_, cascade, Casters::Moving);
        transitionImageLayout(commandBuffer, shadowMap_->image(), aspect, drawLayout, readLayout, tests,
                              vk::AccessFlagBits::eDepthStencilAttachmentWrite, fragment, vk::AccessFlagBits::eShaderRead);
        shadowReadLayoutValid_ = true;
    }

    void Renderer::recordLampShadows(vk::raii::CommandBuffer &commandBuffer, const uint32_t frameIndex,
                                     const VisualAssets &assets, const RenderFrame &frame) {
        constexpr vk::ImageAspectFlags aspect = vk::ImageAspectFlagBits::eDepth;
        constexpr auto readLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
        constexpr auto drawLayout = vk::ImageLayout::eDepthStencilAttachmentOptimal;
        constexpr auto fragment = vk::PipelineStageFlagBits::eFragmentShader;
        constexpr auto transfer = vk::PipelineStageFlagBits::eTransfer;
        const vk::PipelineStageFlags tests =
            vk::PipelineStageFlagBits::eEarlyFragmentTests | vk::PipelineStageFlagBits::eLateFragmentTests;
        const vk::AccessFlags depthAccess =
            vk::AccessFlagBits::eDepthStencilAttachmentRead | vk::AccessFlagBits::eDepthStencilAttachmentWrite;
        if (!lampAtlasReady_) {
            // Both start out readable; no tile is read before it is drawn.
            for (const auto *atlas : {lampFixed_.get(), lampLive_.get()})
                transitionImageLayout(commandBuffer, atlas->image(), aspect, vk::ImageLayout::eUndefined, readLayout,
                                      vk::PipelineStageFlagBits::eTopOfPipe, vk::AccessFlagBits::eNone,
                                      fragment, vk::AccessFlagBits::eShaderRead);
            for (LampTile &tile : lampTiles_)
                tile.fixedValid = tile.moved = false;
            lampAtlasReady_ = true;
        }
        if (frame.spatialRevision != lampSceneRevision_) {
            lampSceneRevision_ = frame.spatialRevision;
            for (LampTile &tile : lampTiles_)
                tile.fixedValid = false;
        }

        std::array<bool, types::kMaxFrameLights> drawFixed{}, copy{}, drawMoving{};
        bool anyFixed = false, anyCopy = false, anyMoving = false;
        for (std::size_t i = 0; i < lampTiles_.size(); ++i) {
            LampTile &tile = lampTiles_[i];
            if (!tile.used)
                continue;
            drawFixed[i] = !tile.fixedValid || tile.fixedViewProj != tile.viewProj;
            drawMoving[i] = std::ranges::any_of(movers_, [&](const glm::vec4 &sphere) {
                return sphereInClip(tile.viewProj, sphere);
            });
            // The live tile is stale if its scenery changed, or if a mover
            // is in it now or was the last time.
            copy[i] = drawFixed[i] || drawMoving[i] || tile.moved;
            tile.fixedValid = true;
            tile.fixedViewProj = tile.viewProj;
            tile.moved = drawMoving[i];
            anyFixed |= drawFixed[i];
            anyCopy |= copy[i];
            anyMoving |= drawMoving[i];
        }
        if (!anyCopy)
            return;

        const uint32_t size = lampLive_->extent().width / kLampTilesAcross;
        const auto tileRect = [size](const std::size_t i) {
            return vk::Rect2D{{static_cast<int32_t>((i % kLampTilesAcross) * size),
                               static_cast<int32_t>((i / kLampTilesAcross) * size)}, {size, size}};
        };
        const auto draw = [&](const ShadowMap &atlas, const auto &wanted, const Casters casters, const bool clear) {
            vk::RenderingAttachmentInfo depthAttachment;
            depthAttachment.imageView = atlas.view();
            depthAttachment.imageLayout = drawLayout;
            depthAttachment.loadOp = vk::AttachmentLoadOp::eLoad;
            depthAttachment.storeOp = vk::AttachmentStoreOp::eStore;
            commandBuffer.beginRendering(
                RenderPipeline::depthOnlyRendering(vk::Rect2D{{0, 0}, atlas.extent()}, depthAttachment));
            commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline_.getShadowPipeline());
            const std::array sets{*descriptorSets_[frameIndex]};
            commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *pipeline_.getShadowPipelineLayout(),
                                             0, sets, {});
            for (std::size_t i = 0; i < lampTiles_.size(); ++i) {
                if (!wanted[i])
                    continue;
                const vk::Rect2D rect = tileRect(i);
                if (clear)
                    commandBuffer.clearAttachments(
                        vk::ClearAttachment{.aspectMask = aspect,
                                            .clearValue = {.depthStencil = {.depth = 1.0f, .stencil = 0}}},
                        vk::ClearRect{.rect = rect, .baseArrayLayer = 0, .layerCount = 1});
                const auto edge = static_cast<float>(size);
                commandBuffer.setViewport(0, vk::Viewport(static_cast<float>(rect.offset.x),
                                                          static_cast<float>(rect.offset.y) + edge, edge, -edge,
                                                          0.0f, 1.0f));
                commandBuffer.setScissor(0, rect);
                drawSceneObjects(commandBuffer, frameIndex, assets, frame, *pipeline_.getShadowPipelineLayout(),
                                 true, false, true, pipeline_, lampTiles_[i].viewProj, casters);
            }
            commandBuffer.endRendering();
        };

        if (anyFixed) {
            transitionImageLayout(commandBuffer, lampFixed_->image(), aspect, readLayout, drawLayout,
                                  transfer | fragment, vk::AccessFlagBits::eNone, tests, depthAccess);
            draw(*lampFixed_, drawFixed, Casters::Fixed, true);
            transitionImageLayout(commandBuffer, lampFixed_->image(), aspect, drawLayout, readLayout,
                                  tests, vk::AccessFlagBits::eDepthStencilAttachmentWrite,
                                  transfer | fragment, vk::AccessFlagBits::eShaderRead);
        }
        transitionImageLayout(commandBuffer, lampFixed_->image(), aspect, readLayout,
                              vk::ImageLayout::eTransferSrcOptimal, tests | fragment,
                              vk::AccessFlagBits::eDepthStencilAttachmentWrite, transfer,
                              vk::AccessFlagBits::eTransferRead);
        transitionImageLayout(commandBuffer, lampLive_->image(), aspect, readLayout,
                              vk::ImageLayout::eTransferDstOptimal, fragment, vk::AccessFlagBits::eShaderRead,
                              transfer, vk::AccessFlagBits::eTransferWrite);
        std::vector<vk::ImageCopy> regions;
        for (std::size_t i = 0; i < lampTiles_.size(); ++i) {
            if (!copy[i])
                continue;
            const vk::Rect2D rect = tileRect(i);
            const vk::Offset3D at{rect.offset.x, rect.offset.y, 0};
            regions.push_back({.srcSubresource = {aspect, 0, 0, 1}, .srcOffset = at,
                               .dstSubresource = {aspect, 0, 0, 1}, .dstOffset = at, .extent = {size, size, 1}});
        }
        commandBuffer.copyImage(lampFixed_->image(), vk::ImageLayout::eTransferSrcOptimal, lampLive_->image(),
                                vk::ImageLayout::eTransferDstOptimal, regions);
        transitionImageLayout(commandBuffer, lampFixed_->image(), aspect, vk::ImageLayout::eTransferSrcOptimal,
                              readLayout, transfer, vk::AccessFlagBits::eTransferRead, transfer | fragment,
                              vk::AccessFlagBits::eShaderRead);
        if (anyMoving) {
            transitionImageLayout(commandBuffer, lampLive_->image(), aspect, vk::ImageLayout::eTransferDstOptimal,
                                  drawLayout, transfer, vk::AccessFlagBits::eTransferWrite, tests, depthAccess);
            draw(*lampLive_, drawMoving, Casters::Moving, false);
            transitionImageLayout(commandBuffer, lampLive_->image(), aspect, drawLayout, readLayout, tests,
                                  vk::AccessFlagBits::eDepthStencilAttachmentWrite, fragment,
                                  vk::AccessFlagBits::eShaderRead);
        } else {
            transitionImageLayout(commandBuffer, lampLive_->image(), aspect, vk::ImageLayout::eTransferDstOptimal,
                                  readLayout, transfer, vk::AccessFlagBits::eTransferWrite, fragment,
                                  vk::AccessFlagBits::eShaderRead);
        }
    }

    void Renderer::recordShadowPass(vk::raii::CommandBuffer &commandBuffer,
                                    const uint32_t frameIndex,
                                    const VisualAssets &assets,
                                    const RenderFrame &frame) {
        const auto shadowLight = std::ranges::find_if(frame.lights, [](const types::Light &light) {
            return light.type == types::LightType::Directional && light.castsShadows;
        });
        const bool anyShadowLight = shadowLight != frame.lights.end();
        // When no light reads the atlas, leave it in its existing shader-read
        // layout instead of issuing a full depth clear and two barriers every
        // frame. The first unlit frame still establishes the descriptor layout.
        // updateFrameUniforms invalidates all cascade caches on unlit frames,
        // so the first lit frame redraws the entire atlas.
        if (!anyShadowLight && shadowReadLayoutValid_)
            return;
        if (anyShadowLight && cascadeKept_) {
            recordKeptCascades(commandBuffer, frameIndex, assets, frame);
            return;
        }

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
                              // Read too: kept cascades are loaded, and the
                              // depth test reads what is there.
                              vk::PipelineStageFlagBits::eEarlyFragmentTests |
                              vk::PipelineStageFlagBits::eLateFragmentTests,
                              vk::AccessFlagBits::eDepthStencilAttachmentRead |
                              vk::AccessFlagBits::eDepthStencilAttachmentWrite);

        vk::RenderingAttachmentInfo depthAttachment;
        depthAttachment.imageView = shadowMap_->view();
        depthAttachment.imageLayout = vk::ImageLayout::eDepthStencilAttachmentOptimal;
        // Kept cascades must survive, so the atlas is loaded whenever one is
        // kept; the quadrants being redrawn are cleared one by one below.
        const bool redrawAll = std::ranges::all_of(cascadeDue_, std::identity{});
        depthAttachment.loadOp = redrawAll ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad;
        // Store so the main pass can sample the written depth values.
        depthAttachment.storeOp = vk::AttachmentStoreOp::eStore;
        depthAttachment.clearValue = {.depthStencil = {.depth = 1.0f, .stencil = 0}};

        const vk::Extent2D shadowExtent = shadowMap_->extent();
        commandBuffer.beginRendering(RenderPipeline::depthOnlyRendering(vk::Rect2D{{0, 0}, shadowExtent}, depthAttachment));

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

        // One cascade per atlas quadrant. Negative-height viewports, same
        // convention as the swapchain pass; the shaders account for it when
        // mapping light-space Y to atlas coordinates.
        const uint32_t half = shadowExtent.width / 2;
        for (uint32_t cascade = 0; anyShadowLight && cascade < 4; ++cascade) {
            if (!cascadeDue_[cascade])
                continue;
            const float x = static_cast<float>((cascade % 2) * half);
            const float y = static_cast<float>((cascade / 2) * half);
            const vk::Viewport viewport(x, y + static_cast<float>(half), static_cast<float>(half),
                                        -static_cast<float>(half), 0.0f, 1.0f);
            const vk::Rect2D scissor{{static_cast<int32_t>(x), static_cast<int32_t>(y)}, {half, half}};
            if (!redrawAll) {
                // Only this quadrant: the kept cascades' depths stay.
                const vk::ClearAttachment clear{.aspectMask = vk::ImageAspectFlagBits::eDepth,
                                                .clearValue = {.depthStencil = {.depth = 1.0f, .stencil = 0}}};
                const vk::ClearRect rect{.rect = scissor, .baseArrayLayer = 0, .layerCount = 1};
                commandBuffer.clearAttachments(clear, rect);
            }
            commandBuffer.setViewport(0, viewport);
            commandBuffer.setScissor(0, scissor);
            const glm::mat4 &viewProj = cascadeViewProj_[cascade];
            drawSceneObjects(commandBuffer, frameIndex, assets, frame, *pipeline_.getShadowPipelineLayout(),
                             true, false, true, pipeline_, viewProj);
            drawInstanced(commandBuffer, frameIndex, assets, frame, *pipeline_.getShadowPipelineLayout(), true, viewProj,
                          cascade);
        }
        // Liquid drops shade only the two nearest cascades: theirs are
        // drop-sized shadows, and those cascades are redrawn often enough
        // (every frame, every other) to follow a moving liquid.
        if (anyShadowLight) {
            const glm::vec3 towardLight = glm::length(shadowLight->directionToLight) > 1.0e-6f
                ? glm::normalize(shadowLight->directionToLight) : glm::vec3{0.0f, 1.0f, 0.0f};
            for (uint32_t cascade = 0; cascade < 2; ++cascade) {
                if (!cascadeDue_[cascade])
                    continue;
                const float x = static_cast<float>((cascade % 2) * half);
                const float y = static_cast<float>((cascade / 2) * half);
                commandBuffer.setViewport(0, vk::Viewport(x, y + static_cast<float>(half), static_cast<float>(half),
                                                          -static_cast<float>(half), 0.0f, 1.0f));
                commandBuffer.setScissor(0, vk::Rect2D{{static_cast<int32_t>(x), static_cast<int32_t>(y)}, {half, half}});
                fluidRenderer_->recordShadows(commandBuffer, frameIndex, frame, *descriptorSets_[frameIndex],
                                              cascadeViewProj_[cascade], towardLight);
            }
        }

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

    namespace {
        // Halton low-discrepancy sequence, base `base`, 1-based index.
        float halton(uint32_t index, const uint32_t base) {
            float result = 0.0f, fraction = 1.0f;
            while (index > 0) {
                fraction /= static_cast<float>(base);
                result += fraction * static_cast<float>(index % base);
                index /= base;
            }
            return result;
        }
    }

    // TAA samples a different sub-pixel position of the scene every frame:
    // the projection is shifted by up to half a scene pixel, and the shift
    // is undone when the history is reprojected. Everything the scene pass
    // and the screen-space passes see is the shifted frame.
    void Renderer::applyJitter(RenderFrame &frame) const {
        frame.projectionUnjittered = frame.camera.projection;
        frame.jittered = false;
        if (frame.post.antiAliasing != AntiAliasing::TAA)
            return;
        const vk::Extent2D swap = swapchain_.getExtent();
        const vk::Extent2D scene = viewportExtent_ ? *viewportExtent_ : sceneExtentFor(swap);
        if (scene.width == 0 || scene.height == 0)
            return;
        constexpr uint32_t kPhases = 16;
        const uint32_t phase = static_cast<uint32_t>(frameNumber_ % kPhases) + 1;
        // NDC spans 2 units over `extent` pixels.
        const float jx = (halton(phase, 2) - 0.5f) * 2.0f / static_cast<float>(scene.width);
        const float jy = (halton(phase, 3) - 0.5f) * 2.0f / static_cast<float>(scene.height);
        glm::mat4 &p = frame.camera.projection;
        // ndc += j  <=>  clip.xy += j * clip.w, and w = P[2][3] * z + P[3][3].
        p[2][0] += jx * p[2][3];
        p[3][0] += jx * p[3][3];
        p[2][1] += jy * p[2][3];
        p[3][1] += jy * p[3][3];
        frame.jittered = true;
    }

    void Renderer::waitForFrameSlot() const {
        // A result other than success is drawFrame's to report: it waits again.
        if (!inFlightFences_.empty())
            (void)device_.getDevice().waitForFences(*inFlightFences_[currentFrame_], true, UINT64_MAX);
    }

    void Renderer::drawFrame(const VisualAssets &assets, const RenderFrame &input) {
        const bool windowless = device_.isHeadless();
        if (windowless && (!viewportExtent_ || viewportExtent_->width == 0 || viewportExtent_->height == 0))
            return;
        RenderFrame frame = input;
        applyJitter(frame);
        sceneVisibility_.update(assets, frame);
        if (frame.lights.size() > types::kMaxFrameLights)
            throw std::length_error("render frame exceeds the supported light limit");
        // Before anything below can skip the frame, so no texture upload is lost.
        if (frame.ui != nullptr)
            uiOverlay_->stage(*frame.ui);

        FrameProfiler &profiler = FrameProfiler::instance();
        using ProfClock = std::chrono::steady_clock;
        const auto profMs = [](ProfClock::duration span) {
            return std::chrono::duration<double, std::milli>(span).count();
        };
        const auto profStart = ProfClock::now();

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
        const auto profAfterWait = ProfClock::now();
        // This slot's previous submission has completed, so its GPU timestamps
        // are ready to read before the command buffer is reset and rewritten.
        readGpuTimestamps(currentFrame_);
        if (gpuTimingEnabled_)
            gpu_markers::collect(currentFrame_);
        // ... and the liquid step it recorded has finished: its report is in.
        if (liquid_ != nullptr && liquidFrames_[currentFrame_] != 0) {
            liquid_->retire(std::exchange(liquidFrames_[currentFrame_], 0));
            for (fluid::LiquidResult &result : liquid_->takeResults())
                liquidResults_.push_back(std::move(result));
        }
        if (windowless) {
            ++frameNumber_;
            updateFrameUniforms(currentFrame_, frame);
            uploadDeformedVertices(currentFrame_, frame);
            uploadInstances(currentFrame_, assets, frame);
            syncViewportTarget(currentFrame_);
            const auto afterUpload = ProfClock::now();
            recordCommandBuffer(currentFrame_, 0, assets, frame);
            const auto afterRecord = ProfClock::now();
            const vk::CommandBuffer commands = *commandBuffers_[currentFrame_];
            vk::SubmitInfo submit;
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &commands;
            device_.getDevice().resetFences(inFlightFence);
            device_.getQueue().submit(submit, inFlightFence);
            lastViewportFrame_ = currentFrame_;
            currentFrame_ = (currentFrame_ + 1) % maxFramesInFlight;
            if (profiler.enabled()) {
                const auto end = ProfClock::now();
                profiler.record(profMs(profAfterWait - profStart), 0.0, profMs(afterUpload - profAfterWait),
                                profMs(afterRecord - afterUpload), 0.0, profMs(end - profStart));
            }
            return;
        }
        const vk::Semaphore imageAvailableSemaphore = *imageAvailableSemaphores_[currentFrame_];
        const auto acquireResult = swapchain_.getSwapchain().acquireNextImage(
            UINT64_MAX, imageAvailableSemaphore);
        const auto profAfterAcquire = ProfClock::now();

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
        ++frameNumber_;
        updateFrameUniforms(currentFrame_, frame);
        uploadDeformedVertices(currentFrame_, frame);
        uploadInstances(currentFrame_, assets, frame);
        syncViewportTarget(currentFrame_);
        const auto profAfterUpload = ProfClock::now();
        recordCommandBuffer(currentFrame_, imageIndex, assets, frame);
        const auto profAfterRecord = ProfClock::now();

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
        if (profiler.enabled()) {
            const auto profEnd = ProfClock::now();
            profiler.record(profMs(profAfterWait - profStart), profMs(profAfterAcquire - profAfterWait),
                            profMs(profAfterUpload - profAfterAcquire), profMs(profAfterRecord - profAfterUpload),
                            profMs(profEnd - profAfterRecord), profMs(profEnd - profStart));
        }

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

    fluid::LiquidWorld *Renderer::liquidWorld() {
        if (liquid_ == nullptr && !liquidFailed_) {
            try {
                liquid_ = std::make_unique<fluid::LiquidWorld>(fluidRenderer_->compute());
            } catch (const std::exception &error) {
                LOG_ERROR("no GPU liquid on this device: {}", error.what());
                liquidFailed_ = true;
            }
        }
        return liquid_.get();
    }

    void Renderer::applyLiquid(const fluid::LiquidFrame &frame) {
        if (frame.empty() && liquid_ == nullptr)
            return;
        if (fluid::LiquidWorld *world = liquidWorld())
            world->apply(frame);
    }

    void Renderer::stepLiquid(const fluid::LiquidFrame &frame) {
        if (frame.empty() && liquid_ == nullptr)
            return;
        fluid::LiquidWorld *world = liquidWorld();
        if (world == nullptr)
            return;
        try {
            world->step(frame);
        } catch (const std::exception &error) {
            LOG_ERROR("the GPU liquid could not step and is switched off: {}", error.what());
            failedLiquid_ = std::move(liquid_);
            liquidFailed_ = true;
            return;
        }
        for (fluid::LiquidResult &result : world->takeResults())
            liquidResults_.push_back(std::move(result));
    }

    std::vector<fluid::LiquidResult> Renderer::takeLiquidResults() {
        return std::exchange(liquidResults_, {});
    }

    std::vector<std::pair<std::string, double>> Renderer::liquidTimings() {
        return liquid_ != nullptr ? liquid_->timings() : std::vector<std::pair<std::string, double>>{};
    }

    void Renderer::recreate() {
        // The swapchain rebuild waits for the device to go idle, which is
        // what makes it safe to throw the old render-finished semaphores
        // away and to hand out fresh image views.
        swapchain_.recreate();
        createDepthResources();
        // A new depth view can reuse the old handle's value: compare-by-
        // handle in the passes that sample depth cannot see the change.
        if (postProcess_) postProcess_->invalidateDepth();
        if (atmosphere_) atmosphere_->invalidateDepth();
        createRenderFinishedSemaphores();

        // we rebuilt bruh
        recommendRebuild_ = false;
    }
}
