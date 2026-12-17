#ifndef YORK_RENDERER_HXX
#define YORK_RENDERER_HXX

#include <cstdint>
#include <cstddef>
#include <memory>
#include <array>
#include <chrono>
#include <span>
#include <unordered_map>
#include <vector>

#include <optional>

#include "device.hxx"
#include "depth_buffer.hxx"
#include "frame_overlay.hxx"
#include "render_pipeline.hxx"
#include "render_target.hxx"
#include "shadow_map.hxx"
#include "swapchain.hxx"
#include "render_frame.hxx"
#include "atmosphere.hxx"
#include "post_process.hxx"
#include "fluid_renderer.hxx"
#include "screen_effects.hxx"
#include "stain_atlases.hxx"
#include "ui_overlay.hxx"

#include <glm/glm.hpp>

#include "types/uniform_buffer.hxx"

namespace york::render {
    class VisualAssets;

    struct alignas(16) GpuLight {
        glm::vec4 positionType{};
        glm::vec4 directionRange{};
        glm::vec4 colorIntensity{};
        glm::vec4 spotAndShadow{};
    };

    // std140 frame contract shared by the forward and shadow programs.
    struct alignas(16) FrameUniforms {
        glm::mat4 view{1.0f};
        glm::mat4 projection{1.0f};
        glm::mat4 lightViewProj{1.0f};
        glm::vec4 cameraPosition{};
        glm::vec4 ambientColor{};
        glm::uvec4 counts{}; // x = active lights, y = shadow light index + 1, w = grass touches
        std::array<GpuLight, types::kMaxFrameLights> lights{};
        // ---- Sky, atmosphere, fog, clouds, wind (frame_uniforms.glsl) ----
        glm::mat4 inverseViewProjection{1.0f};
        glm::vec4 sunDirection{};   // xyz toward the sun, w = illuminance
        glm::vec4 sunColor{};       // rgb tint, a = angular radius
        glm::vec4 moonDirection{};  // xyz toward the moon, w = illuminance
        glm::vec4 moonParams{};     // x angular radius, y lit fraction, z stars, w time (s)
        glm::vec4 atmosphere{};     // x Rayleigh, y Mie scale, z Mie g, w sky ambient
        glm::vec4 groundAlbedo{};   // rgb, a = 1 when the sky is on
        glm::vec4 fog{};            // x density, y height falloff, z base height, w anisotropy
        glm::vec4 fogAlbedo{};      // rgb, a = volumetric light strength
        glm::vec4 clouds{};         // x cover, y density, z altitude, w thickness
        glm::vec4 cloudExtra{};     // xy wind offset (m), z 1 when on, w volumetric distance
        glm::vec4 wind{};           // xyz m/s, w gustiness
        glm::vec4 cloudColor{};     // rgb, a unused
        // Cascaded shadows: four light-space projections, each drawn into
        // one quadrant of the shadow atlas (0 top-left, 1 top-right, 2
        // bottom-left, 3 bottom-right), smallest and sharpest first.
        glm::mat4 cascadeViewProj[4]{};
        // x: world size of one shadow texel, y: cascade radius.
        glm::vec4 cascadeParams[4]{};
        // ---- Grass (grass.vert): tint table and trampling, counts.w touches ----
        glm::vec4 grassTint[8]{};
        glm::vec4 grassTouch[GrassFrameData::kMaxTouches]{};     // xyz position, w radius
        glm::vec4 grassTouchInfo[GrassFrameData::kMaxTouches]{}; // script pressure/blood or collider half-axis/radius
        // ---- Weather (standard.frag): wet surfaces, puddles, ripples ----
        glm::vec4 weather{};     // x wetness, y rain, z time (s), w 1 when the liquid stain map is in use
        glm::vec4 liquidStainArea{}; // xy world x/z of texel 0, z 1 / (cell size * map size), w cell size
    };

    static_assert(sizeof(GpuLight) == 64);
    static_assert(sizeof(FrameUniforms) == 1264 + 64 + 12 * 16 + 4 * 64 + 4 * 16 + 8 * 16 + 2 * 16 * 16 + 2 * 16);
    static_assert(offsetof(FrameUniforms, inverseViewProjection) == 1264);
    static_assert(offsetof(FrameUniforms, projection) == 64);
    static_assert(offsetof(FrameUniforms, lightViewProj) == 128);
    static_assert(offsetof(FrameUniforms, cameraPosition) == 192);
    static_assert(offsetof(FrameUniforms, ambientColor) == 208);
    static_assert(offsetof(FrameUniforms, counts) == 224);
    static_assert(offsetof(FrameUniforms, lights) == 240);

    class Renderer {
    public:
        Renderer(Device &device, Swapchain &swapchain,
            const RenderPipeline &pipeline, types::UniformRegistry &uniformRegistry);
        ~Renderer();

        Renderer(const Renderer &) = delete;
        Renderer &operator=(const Renderer &) = delete;

        void initialize();

        // Acquires an image, submits the draw and presents it.
        void drawFrame(const VisualAssets &assets, const RenderFrame &frame);

        // ---- The GPU liquid (fluid::LiquidWorld, made on first use) -------
        // Queues a frame's liquid commands (RenderFrame::liquid); call for
        // every frame, before anything can skip drawing it. The next drawn
        // frame steps the liquid before its shadow pass, and its report comes
        // back once that frame's fence signals.
        void applyLiquid(const fluid::LiquidFrame &frame);
        // Steps the liquid now, waiting for the GPU (a host stepping the
        // world without drawing it).
        void stepLiquid(const fluid::LiquidFrame &frame);
        // Reports finished since the last take, oldest first.
        [[nodiscard]] std::vector<fluid::LiquidResult> takeLiquidResults();
        // GPU milliseconds per solver phase of its newest finished frame.
        [[nodiscard]] std::vector<std::pair<std::string, double>> liquidTimings();
        // Public so tests can check the jitter; shifts frame.camera.projection for TAA.
        void applyJitter(RenderFrame &frame) const;

        [[nodiscard]] uint32_t getFrameIndex() const
            { return currentFrame_; }

        // Rebuilds the swapchain and everything that depends on the number of
        // swapchain images. Has to be called when the window was resized and
        // when the swapchain reports itself as out of date.
        void recreate();

        // nullopt draws the scene straight into the window (the standalone
        // player). Any extent switches to offscreen mode: the scene goes into
        // a viewport target of that size and the window pass only runs the
        // overlay. A zero-area extent keeps offscreen mode but skips the scene.
        // Targets are rebuilt lazily, per frame slot, once that slot's fence
        // has signalled, so resizing never stalls the device.
        void setViewportExtent(std::optional<vk::Extent2D> extent);
        [[nodiscard]] inline std::optional<vk::Extent2D> getViewportExtent() const
            { return viewportExtent_; }
        // Internal render resolution for the standalone window path, as a
        // fraction of the swapchain extent (1.0 = native). The whole scene and
        // its post chain render at this lower resolution; the tonemap linearly
        // upscales into the full-size swapchain, while the UI and screen
        // effects stay crisp at native. The dominant GPU cost here is opaque
        // fill (terrain + trees), so this scales frame time roughly with the
        // pixel count. YORK_RENDER_SCALE overrides it for tuning.
        void setRenderScale(float scale);
        // Shadow atlas edge; takes effect at initialize() (0 = default).
        // Before initialize() it only records the size; after, it rebuilds the
        // atlas (idling the GPU), so call it from the thread that renders.
        void setShadowMapSize(uint32_t size);
        [[nodiscard]] inline float renderScale() const { return renderScale_; }
        [[nodiscard]] vk::Extent2D sceneExtent() const {
            return viewportExtent_ ? *viewportExtent_ : sceneExtentFor(swapchain_.getExtent());
        }
        void setOverlay(OverlayRecorder recorder);

        // Waits for the last frame that drew into a viewport target and copies
        // that image back to the CPU. Slow; meant for tests, thumbnails and
        // screenshots, never per frame.
        [[nodiscard]] CapturedImage captureViewport();
        // Forgets temporal (TAA) history; see PostProcess::invalidateHistory.
        void invalidateTemporalHistory() noexcept;
        // The exposure multiplier the last frame was tonemapped with.
        [[nodiscard]] float exposure() const noexcept { return postProcess_ ? postProcess_->exposure() : 1.0f; }

    private:
        void createCommandPool();
        void createCommandBuffers();
        void createSyncObjects();
        void createRenderFinishedSemaphores();
        void recordCommandBuffer(uint32_t frameIndex, uint32_t imageIndex,
                                 const VisualAssets &assets, const RenderFrame &frame);

        // Records the layout transition of an image. Dynamic rendering does
        // not transition the attachments for the application, so the swapchain
        // image, the depth attachment, and the shadow map all have to be moved
        // through their layouts explicitly.
        static void transitionImageLayout(vk::raii::CommandBuffer &commandBuffer,
                                         vk::Image image,
                                         vk::ImageAspectFlags aspectMask,
                                         vk::ImageLayout oldLayout,
                                         vk::ImageLayout newLayout,
                                         vk::PipelineStageFlags srcStageMask,
                                         vk::AccessFlags srcAccessMask,
                                         vk::PipelineStageFlags dstStageMask,
                                         vk::AccessFlags dstAccessMask);

        // Opaque + transparent forward pass into any colour/depth pair. The
        // caller moves the colour image out of COLOR_ATTACHMENT_OPTIMAL again.
        // `sceneExtent` is where the scene and its HDR post chain draw;
        // `outputExtent` is the final tonemap/screen-effect/UI target. They
        // differ when renderScale_ < 1 (the window path renders smaller and the
        // tonemap upscales); for the offscreen editor viewport they are equal.
        void recordScenePass(vk::raii::CommandBuffer &commandBuffer, uint32_t frameIndex,
                             vk::Image colorImage, vk::ImageView colorView,
                             vk::Extent2D sceneExtent, vk::Extent2D outputExtent,
                             const DepthBuffer &depthBuffer,
                             const VisualAssets &assets, const RenderFrame &frame,
                             bool colorIsTransferSource);
        // The scene render extent for a given output (window) extent, after
        // applying renderScale_ (never zero on a non-zero input).
        [[nodiscard]] vk::Extent2D sceneExtentFor(vk::Extent2D outputExtent) const;
        void recordOverlayPass(vk::raii::CommandBuffer &commandBuffer, uint32_t frameIndex,
                               vk::ImageView swapchainView, vk::Extent2D extent);
        // Brings this slot's viewport target in line with the requested
        // extent. Only called after the slot's fence was waited on.
        void syncViewportTarget(uint32_t frameIndex);

        void createUniformResources();
        void updateFrameUniforms(uint32_t frameIndex, const RenderFrame &frame);
        struct SceneVisibility {
            struct Item { glm::vec3 lo, hi; std::size_t index; };
            struct Node { glm::vec3 lo, hi; std::size_t begin, end, left{}, right{}; };
            std::vector<Item> items;
            std::vector<Node> nodes;
            std::vector<std::size_t> uncached;
            // Camera list is read by both opaque and blended passes, and
            // every shadow cascade queries its own light-space clip volume.
            std::vector<std::size_t> camera;
            std::vector<std::size_t> shadow;
            std::size_t prefix{};
            std::uint64_t revision{};
            bool cameraPrepared{};
            void update(const VisualAssets &assets, const RenderFrame &frame);
            std::size_t build(std::size_t begin, std::size_t end);
            void query(std::size_t node, const glm::mat4 &clip, std::vector<std::size_t> &out) const;
            void select(const glm::mat4 &clip, std::size_t frameItems, std::vector<std::size_t> &out) const;
        };
        // Draw calls are recorded sequentially on the render-owning thread.
        mutable SceneVisibility sceneVisibility_;
        void recordShadowPass(vk::raii::CommandBuffer &commandBuffer,
                              uint32_t frameIndex, const VisualAssets &assets,
                              const RenderFrame &frame);
        void drawSceneObjects(vk::raii::CommandBuffer &commandBuffer,
                              uint32_t frameIndex,
                              const VisualAssets &assets,
                              const RenderFrame &frame,
                              const vk::PipelineLayout &pipelineLayout,
                              bool bindMaterials,
                              bool transparentPass,
                              bool shadowPass,
                              const RenderPipeline &pipeline,
                              const glm::mat4 &shadowViewProj = glm::mat4{1.0f}) const;
        // Copies every item's deformedVertices into this slot's ring and
        // records where each landed. Runs after the slot's fence, before
        // recording, so every pass of the frame reads the same vertices.
        void uploadDeformedVertices(uint32_t frameIndex, const RenderFrame &frame);
        // Same for every InstanceBatch's transforms (one offset per batch).
        void uploadInstances(uint32_t frameIndex, const VisualAssets &assets, const RenderFrame &frame);
        // Lays the frame's stains into the parts' atlases and runs their
        // updates (StainAtlases), before any pass samples them. After
        // uploadDeformedVertices: skinned parts splat what is drawn.
        void recordStains(vk::raii::CommandBuffer &commandBuffer, uint32_t frameIndex, const VisualAssets &assets,
                          const RenderFrame &frame);
        void drawInstanced(vk::raii::CommandBuffer &commandBuffer, uint32_t frameIndex,
                           const VisualAssets &assets, const RenderFrame &frame,
                           const vk::PipelineLayout &pipelineLayout, bool shadowPass,
                           const glm::mat4 &shadowViewProj = glm::mat4{1.0f}, uint32_t cascade = 0) const;
        // Callers guarantee the device is idle (initialize and the swapchain
        // recreate path both wait); the depth buffer is size-locked to the
        // swapchain extent and rebuilt together with it.
        void createDepthResources();
        void createShadowResources();

        vk::raii::DescriptorPool descriptorPool_{nullptr};
        std::vector<vk::raii::DescriptorSet> descriptorSets_;
        std::unique_ptr<DepthBuffer> depthBuffer_;
        std::unique_ptr<ShadowMap> shadowMap_;
        std::unique_ptr<Atmosphere> atmosphere_;
        std::unique_ptr<PostProcess> postProcess_;
        std::unique_ptr<FluidRenderer> fluidRenderer_;
        // Null until a frame asks for liquid, and if it could not be made.
        [[nodiscard]] fluid::LiquidWorld *liquidWorld();
        std::unique_ptr<fluid::LiquidWorld> liquid_;
        bool liquidFailed_{false};
        std::vector<fluid::LiquidResult> liquidResults_;
        std::unique_ptr<StainAtlases> stainAtlases_;
        std::chrono::steady_clock::time_point stainClock_{std::chrono::steady_clock::now()};
        std::unique_ptr<ScreenEffects> screenEffects_;
        std::unique_ptr<UiOverlay> uiOverlay_;
        // The shadow map toggles between the depth attachment layout (during
        // the pass) and the shader-read layout (during the main pass). The
        // first frame starts from UNDEFINED instead.
        std::array<glm::mat4, 4> cascadeViewProj_{};
        bool shadowReadLayoutValid_{false};
        // Cascade caching: the two near cascades redraw every frame; the
        // wide ones every 2nd and 4th frame (staggered), keeping their atlas
        // quadrant in between. A kept cascade is sampled with the projection
        // it was drawn with, so it stays correct, just a few frames old -- at
        // 24 m and beyond. Anything that would make it wrong (light turned,
        // radius changed, camera moved a fifth of the cascade) redraws it.
        struct CascadeCache {
            glm::mat4 viewProj{1.0f};
            glm::vec4 params{};
            glm::vec3 direction{};
            glm::vec3 centre{};
            float radius{};
            bool valid{false};
        };
        std::array<CascadeCache, 4> cascadeCache_{};
        // Which cascades this frame draws (the others keep their pixels).
        std::array<bool, 4> cascadeDue_{true, true, true, true};

        static constexpr uint32_t maxFramesInFlight = 1;

        // Host-visible vertex memory for CPU-skinned meshes, one per frame
        // slot so the CPU never writes what the GPU may still read. Grows to
        // fit and is kept mapped.
        struct DeformedVertexRing {
            vk::raii::DeviceMemory memory{nullptr};
            vk::raii::Buffer buffer{nullptr};
            vk::DeviceSize capacity{};
            void *mapped{};
            // Byte offset per RenderFrame item; kNoDeformation for static ones.
            std::vector<vk::DeviceSize> offsets;
        };
        static constexpr vk::DeviceSize kNoDeformation = ~vk::DeviceSize{0};
        std::array<DeformedVertexRing, maxFramesInFlight> deformedRings_;
        std::array<std::unordered_map<std::size_t, vk::DeviceSize>, maxFramesInFlight> indexedDeformedOffsets_;
        [[nodiscard]] vk::DeviceSize deformedOffset(uint32_t slot, std::size_t item) const;
        [[nodiscard]] std::size_t nonSpatialCount(std::size_t size) const;
        [[nodiscard]] std::size_t nonSpatialIndex(std::size_t i) const;
        std::array<DeformedVertexRing, maxFramesInFlight> instanceRings_;
        // Per instanced batch of the frame being recorded: how many of its
        // transforms survived the main-camera frustum cull and were compacted
        // into instanceRings_ at ring.offsets[index]. Grass batches (drawn
        // from the resident clump pool) and shadow-only batches stay 0.
        std::array<std::vector<uint32_t>, maxFramesInFlight> instanceCounts_;
        struct ShadowInstances {
            std::vector<vk::DeviceSize> offsets;
            std::vector<uint32_t> counts;
        };
        std::array<std::array<ShadowInstances, 4>, maxFramesInFlight> shadowInstances_;
        // Grows `ring` (idle: its slot's fence has signalled) to `bytes`.
        void reserveRing(DeformedVertexRing &ring, vk::DeviceSize bytes);

        // Grass clumps resident on the GPU. Each grass tile's clump list is
        // copied in once, under the batch's residentKey, and drawn from here
        // with a first-instance offset every frame after, so the per-frame
        // cost of grass on the CPU is a few draw calls rather than copying
        // every clump. One buffer, a first-fit range allocator; a list nobody
        // has drawn for kGrassEvictFrames is freed (by then no frame in flight
        // can still read it). Growing copies into a bigger buffer and retires
        // the old one until the frames that may use it have finished.
        struct GrassPool {
            struct Range {
                uint32_t first{};
                uint32_t count{};
            };
            struct Entry {
                Range range;
                uint64_t lastUsed{};
            };
            struct Retired {
                vk::raii::Buffer buffer{nullptr};
                vk::raii::DeviceMemory memory{nullptr};
                uint64_t until{};
            };
            vk::raii::DeviceMemory memory{nullptr};
            vk::raii::Buffer buffer{nullptr};
            void *mapped{};
            uint32_t capacity{}; // clumps
            std::vector<Range> free; // sorted by first, never adjacent
            std::unordered_map<uint64_t, Entry> entries;
            std::vector<Retired> retired;
        };
        static constexpr uint64_t kGrassEvictFrames = maxFramesInFlight + 2;
        GrassPool grassPool_;
        // Per batch of the frame being recorded: its first clump in the pool.
        std::vector<uint32_t> grassFirst_;
        // Counts drawFrame calls; orders evictions against frames in flight.
        uint64_t frameNumber_{};
        // Makes `key`'s list resident (copying it in if new) and returns its
        // first clump.
        uint32_t residentGrass(uint64_t key, std::span<const GrassClump> clumps);
        uint32_t allocateGrass(uint32_t count);
        void freeGrass(GrassPool::Range range);
        void growGrassPool(uint32_t atLeast);
        // Frees lists not drawn lately and buffers no frame can still use.
        void collectGrass();

        // One target per frame slot: frame N+1 may draw the scene while frame
        // N's overlay still samples its image, so they cannot share one.
        struct ViewportSlot {
            std::unique_ptr<RenderTarget> target;
            uint64_t generation{};
        };
        std::array<ViewportSlot, maxFramesInFlight> viewportSlots_;

        // The liquid stain map (set 0 binding 3): the GPU liquid's surface
        // layer's stains on the ground (fluid::SurfaceLayer::stainMap()), which
        // the grass is tinted by. One image per frame slot, copied from the
        // layer each frame it steps (the slot that is drawing may still
        // sample its own).
        static constexpr uint32_t kLiquidStainMapSize = 256;
        struct StainMapSlot {
            vk::raii::DeviceMemory memory{nullptr};
            vk::raii::Image image{nullptr};
            vk::raii::ImageView view{nullptr};
            bool initialized{false};
            bool holds{false}; // it holds a copy of the layer's map
        };
        std::array<StainMapSlot, maxFramesInFlight> stainMapSlots_;
        vk::raii::Sampler stainMapSampler_{nullptr};
        void createStainMapResources();
        // Copies the surface layer's stain map into the slot's image (after
        // the liquid's record() in the same command buffer).
        void uploadStainMap(vk::raii::CommandBuffer &commandBuffer, uint32_t frameIndex);
        std::optional<vk::Extent2D> viewportExtent_;
        // Scene render resolution as a fraction of the swapchain (window path).
        float renderScale_{1.0f};
        uint32_t shadowMapSize_{0};
        uint64_t nextViewportGeneration_{1};
        // Slot of the most recent submission that drew into a viewport
        // target; captureViewport reads from it.
        std::optional<uint32_t> lastViewportFrame_;
        OverlayRecorder overlayRecorder_;

        Device &device_;
        Swapchain &swapchain_;
        const RenderPipeline &pipeline_;
        types::UniformRegistry &uniformRegistry_;

        vk::raii::CommandPool commandPool_{nullptr};
        // One command buffer per frame in flight, not one per swapchain image.
        // The fence of the frame slot guards the command buffer that is about
        // to be re-recorded, so the question whether it is still in flight
        // never has to be answered by tracking image indices.
        std::vector<vk::raii::CommandBuffer> commandBuffers_;
        // One image-available semaphore per frame in flight: it is
        // signalled by the acquire and consumed by the submit of the very
        // same frame.
        std::vector<vk::raii::Semaphore> imageAvailableSemaphores_;
        // One render-finished semaphore per swapchain image, indexed by the
        // acquired image. A semaphore may not be signalled again while the
        // presentation engine may still be waiting for it, and that is
        // exactly the lifetime of one swapchain image.
        std::vector<vk::raii::Semaphore> renderFinishedSemaphores_;
        std::vector<vk::raii::Fence> inFlightFences_;
        uint32_t currentFrame_{0};
        bool recommendRebuild_{false};

        // GPU pass timing (opt-in, YORK_FRAME_TIMING). Each frame slot owns a
        // contiguous run of timestamp queries; the deltas between the stage
        // boundaries below are the per-pass GPU cost. Results are read back
        // after the slot's fence signals, one frame later, so the readback
        // never stalls the pipeline.
        enum GpuStage : uint32_t { Begin, AfterPreparation, AfterShadow, AfterSky, AfterOpaque, AfterFog, AfterPost, End, kGpuStages };
        void createGpuTimestamps();
        void writeGpuStage(vk::raii::CommandBuffer &commandBuffer, uint32_t frameIndex, GpuStage stage);
        void readGpuTimestamps(uint32_t frameIndex);
        vk::raii::QueryPool timestampPool_{nullptr};
        double timestampPeriodNs_{0.0};
        bool gpuTimingEnabled_{false};
        std::array<bool, maxFramesInFlight> gpuStageWritten_{};
        // The liquid's solver frame each slot recorded (0: none).
        std::array<uint64_t, maxFramesInFlight> liquidFrames_{};
    };
}

#endif //YORK_RENDERER_HXX
