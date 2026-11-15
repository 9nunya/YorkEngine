#ifndef YORK_RENDERER_HXX
#define YORK_RENDERER_HXX

#include <cstdint>
#include <cstddef>
#include <memory>
#include <array>

#include <optional>

#include "device.hxx"
#include "depth_buffer.hxx"
#include "frame_overlay.hxx"
#include "render_pipeline.hxx"
#include "render_target.hxx"
#include "shadow_map.hxx"
#include "swapchain.hxx"
#include "render_frame.hxx"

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
        glm::uvec4 counts{}; // x = active lights, y = shadow light index + 1
        std::array<GpuLight, types::kMaxFrameLights> lights{};
    };

    static_assert(sizeof(GpuLight) == 64);
    static_assert(sizeof(FrameUniforms) == 1264);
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
        void setOverlay(OverlayRecorder recorder);

        // Waits for the last frame that drew into a viewport target and copies
        // that image back to the CPU. Slow; meant for tests, thumbnails and
        // screenshots, never per frame.
        [[nodiscard]] CapturedImage captureViewport();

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
        void recordScenePass(vk::raii::CommandBuffer &commandBuffer, uint32_t frameIndex,
                             vk::Image colorImage, vk::ImageView colorView,
                             vk::Extent2D extent, const DepthBuffer &depthBuffer,
                             const VisualAssets &assets, const RenderFrame &frame);
        void recordOverlayPass(vk::raii::CommandBuffer &commandBuffer, uint32_t frameIndex,
                               vk::ImageView swapchainView, vk::Extent2D extent);
        // Brings this slot's viewport target in line with the requested
        // extent. Only called after the slot's fence was waited on.
        void syncViewportTarget(uint32_t frameIndex);

        void createUniformResources();
        void updateFrameUniforms(uint32_t frameIndex, const RenderFrame &frame);
        void recordShadowPass(vk::raii::CommandBuffer &commandBuffer,
                              uint32_t frameIndex, const VisualAssets &assets,
                              const RenderFrame &frame);
        static void drawSceneObjects(vk::raii::CommandBuffer &commandBuffer,
                                     const VisualAssets &assets,
                                     const RenderFrame &frame,
                                     const vk::PipelineLayout &pipelineLayout,
                                     bool bindMaterials,
                                     bool transparentPass,
                                     bool shadowPass,
                                     const RenderPipeline &pipeline);
        // Callers guarantee the device is idle (initialize and the swapchain
        // recreate path both wait); the depth buffer is size-locked to the
        // swapchain extent and rebuilt together with it.
        void createDepthResources();
        void createShadowResources();

        vk::raii::DescriptorPool descriptorPool_{nullptr};
        std::vector<vk::raii::DescriptorSet> descriptorSets_;
        std::unique_ptr<DepthBuffer> depthBuffer_;
        std::unique_ptr<ShadowMap> shadowMap_;
        // The shadow map toggles between the depth attachment layout (during
        // the pass) and the shader-read layout (during the main pass). The
        // first frame starts from UNDEFINED instead.
        bool shadowReadLayoutValid_{false};

        static constexpr uint32_t maxFramesInFlight = 2;

        // One target per frame slot: frame N+1 may draw the scene while frame
        // N's overlay still samples its image, so they cannot share one.
        struct ViewportSlot {
            std::unique_ptr<RenderTarget> target;
            uint64_t generation{};
        };
        std::array<ViewportSlot, maxFramesInFlight> viewportSlots_;
        std::optional<vk::Extent2D> viewportExtent_;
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
    };
}

#endif //YORK_RENDERER_HXX
