#ifndef YORK_VISUAL_ENGINE_HXX
#define YORK_VISUAL_ENGINE_HXX

#include <functional>
#include <span>
#include <optional>
#include <vector>

#include "platform/window.hxx"
#include "render/gpu_rating.hxx"
#include "render/render_frame.hxx"
#include "render/render_pipeline.hxx"
#include "render/renderer.hxx"
#include "render/swapchain.hxx"
#include "render/visual_assets.hxx"
#include "types/scene_data.hxx"

namespace york::render {
    // Borrowed Vulkan handles for a UI renderer that records into the window
    // pass (Dear ImGui's Vulkan backend). Valid until the VisualEngine dies.
    struct GpuHandles {
        uint32_t apiVersion{};
        vk::Instance instance;
        vk::PhysicalDevice physicalDevice;
        vk::Device device;
        uint32_t graphicsQueueFamily{};
        vk::Queue graphicsQueue;
        uint32_t swapchainImageCount{};
        vk::Format windowColorFormat{};
        PFN_vkGetInstanceProcAddr getInstanceProcAddr{};
    };

    // Owns the GPU rendering runtime and uploaded visual assets. The host owns
    // the window and supplies a borrowed frame snapshot each call.
    class VisualEngine {
    public:
        explicit VisualEngine(platform::Window &window);
        // Capture the regular renderer on a Vulkan device without a surface.
        explicit VisualEngine(vk::Extent2D captureExtent);
        ~VisualEngine();

        VisualEngine(const VisualEngine &) = delete;
        VisualEngine &operator=(const VisualEngine &) = delete;

        void setForwardShaderProgram(const ShaderProgramSpec &spec);
        void setShaderDirectory(std::filesystem::path directory);
        // Packed game: compiled SPIR-V by shader name (see RenderPipeline).
        void setShaderProvider(std::function<std::optional<std::vector<uint32_t>>(std::string_view)> provider);
        void initialize();
        [[nodiscard]] SceneAssetHandles loadSceneData(const types::VisualAssetBundle &data);
        // See VisualAssets::prepareSceneData. Under the same lock as loadSceneData.
        [[nodiscard]] bool prepareSceneData(const std::shared_ptr<const types::VisualAssetBundle> &data,
                                            double budgetMilliseconds)
            { return !initialized_ || assets_.prepareSceneData(data, budgetMilliseconds); }
        // Frees meshes once no frame in flight can still draw them (a few
        // renderFrame calls later). Their ids must not be drawn again.
        void releaseMeshes(std::span<const MeshId> meshes);
        // Frees everything one loadSceneData call made, the same way.
        void releaseSceneData(SceneAssetHandles handles);
        // See VisualAssets::swapMaterialResources. Call with the same lock
        // that serialises loadSceneData against renderFrame.
        void swapMaterialResources(MaterialId a, MaterialId b) { assets_.swapMaterialResources(a, b); }
        void renderFrame(const RenderFrame &frame);
        // Until the GPU has room for another frame. Input read after this is not
        // kept waiting for it. Safe from the thread that calls renderFrame.
        void waitForFrameSlot() const;
        // The GPU liquid (Renderer::stepLiquid and takeLiquidResults).
        void stepLiquid(const fluid::LiquidFrame &frame);
        [[nodiscard]] std::vector<fluid::LiquidResult> takeLiquidResults() { return renderer_.takeLiquidResults(); }
        [[nodiscard]] std::vector<std::pair<std::string, double>> liquidTimings() { return renderer_.liquidTimings(); }

        // Render-to-texture for hosts that composite the scene themselves (the
        // editor viewport panel). nullopt, the default, draws straight into the
        // window. See Renderer::setViewportExtent.
        void setViewportExtent(std::optional<vk::Extent2D> extent);
        [[nodiscard]] std::optional<vk::Extent2D> getViewportExtent() const;
        // Internal render resolution for the window path (see
        // Renderer::setRenderScale). 1.0 = native; lower trades sharpness for a
        // large fill-bound GPU saving. YORK_RENDER_SCALE overrides it.
        void setRenderScale(float scale);
        [[nodiscard]] double takeGpuFrameMs() { return renderer_.takeGpuFrameMs(); }
        [[nodiscard]] float renderScale() const { return renderer_.renderScale(); }
        [[nodiscard]] vk::Extent2D sceneExtent() const { return renderer_.sceneExtent(); }
        // Shadow atlas edge, before initialize() (0 = default 4096).
        void setShadowMapSize(uint32_t size);
        // The same for the atlas the lamps' shadows share.
        void setLampShadowSize(uint32_t size);
        // Pixels a simplified mesh may stray from the full one (1.5).
        void setLodPixelError(float pixels);
        // Plainer shadows, no parallax and coarser fog, for weak GPUs.
        void setLite(bool lite) { renderer_.setLite(lite); }
        // Times this GPU (after initialize(), between frames).
        [[nodiscard]] GpuRating rateGpu() const;
        [[nodiscard]] GpuRating describeGpu() const { return render::describeGpu(device_); }
        // Records the host's UI into the window pass in offscreen mode.
        void setOverlay(OverlayRecorder recorder);
        [[nodiscard]] CapturedImage captureViewport();
        // Forgets temporal (TAA) history before a frame from another camera.
        void invalidateTemporalHistory() noexcept;
        // Colour format of the window pass; overlay pipelines are built for it.
        [[nodiscard]] vk::Format getWindowColorFormat() const;
        [[nodiscard]] GpuHandles gpuHandles() const;
        // For hosts tearing down GPU objects they created against gpuHandles().
        void waitIdle() const;

    private:
        void reportReset() const;
        platform::Window *window_{nullptr};
        Device device_;
        types::UniformRegistry uniformRegistry_{};
        RenderPipeline pipeline_;
        Swapchain swapchain_;
        VisualAssets assets_;
        Renderer renderer_;
        // Meshes to free, with the frame count at which that is safe.
        std::vector<std::pair<MeshId, uint64_t>> retiredMeshes_;
        std::vector<std::pair<SceneAssetHandles, uint64_t>> retiredBundles_;
        uint64_t frameCount_{};
        bool initializationAttempted_{false};
        bool initialized_{false};
    };
}

#endif // YORK_VISUAL_ENGINE_HXX
