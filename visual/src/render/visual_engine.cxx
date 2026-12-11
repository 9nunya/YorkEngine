#include "render/visual_engine.hxx"

#include <stdexcept>

#include "render/vulkan_loader.hxx"

namespace york::render {
    VisualEngine::VisualEngine(platform::Window &window)
        : window_{window}, device_{window_}, pipeline_{device_, uniformRegistry_},
          swapchain_{device_}, assets_{device_, pipeline_},
          renderer_{device_, swapchain_, pipeline_, uniformRegistry_} {}

    VisualEngine::~VisualEngine() = default;

    void VisualEngine::setForwardShaderProgram(const ShaderProgramSpec &spec) {
        if (initializationAttempted_)
            throw std::logic_error("forward shader program must be configured before initialization");
        pipeline_.setProgram(spec);
    }

    void VisualEngine::setShaderProvider(std::function<std::optional<std::vector<uint32_t>>(std::string_view)> provider) {
        if (initializationAttempted_)
            throw std::logic_error("shader provider must be configured before initialization");
        pipeline_.setShaderProvider(std::move(provider));
    }

    void VisualEngine::setShaderDirectory(std::filesystem::path directory) {
        if (initializationAttempted_)
            throw std::logic_error("shader directory must be configured before initialization");
        pipeline_.setShaderDirectory(std::move(directory));
    }

    void VisualEngine::initialize() {
        if (initializationAttempted_)
            throw std::logic_error("VisualEngine initialization has already been attempted");
        initializationAttempted_ = true;

        initializeVulkanLoader();
        device_.initialize();
        uniformRegistry_.registerUniformBuffer<FrameUniforms>({
            .binding = 0,
            .stage = ShaderStage::VertexAndFragment,
        });
        pipeline_.initialize();
        swapchain_.initialize(pipeline_.getColorFormat());
        assets_.initialize();
        renderer_.initialize();
        initialized_ = true;
    }

    SceneAssetHandles VisualEngine::loadSceneData(const types::VisualAssetBundle &data) {
        if (!initialized_)
            throw std::logic_error("initialize VisualEngine before loading scene assets");
        return assets_.loadSceneData(data);
    }

    void VisualEngine::releaseMeshes(const std::span<const MeshId> meshes) {
        // Every frame slot has been fenced again by then.
        for (const MeshId mesh : meshes)
            retiredMeshes_.emplace_back(mesh, frameCount_ + 4);
    }

    void VisualEngine::releaseSceneData(SceneAssetHandles handles) {
        retiredBundles_.emplace_back(std::move(handles), frameCount_ + 4);
    }

    void VisualEngine::renderFrame(const RenderFrame &frame) {
        if (!initialized_)
            throw std::logic_error("initialize VisualEngine before rendering");
        const auto [width, height] = window_.framebufferSize();
        if (width <= 0 || height <= 0)
            return;
        if (window_.consumeResize())
            renderer_.recreate();
        // Counted in submitted frames: drawFrame waits on the slot's fence,
        // so a few submissions later nothing can still use a retired mesh.
        ++frameCount_;
        std::erase_if(retiredMeshes_, [&](const std::pair<MeshId, uint64_t> &entry) {
            if (entry.second > frameCount_)
                return false;
            assets_.releaseMesh(entry.first);
            return true;
        });
        std::erase_if(retiredBundles_, [&](const std::pair<SceneAssetHandles, uint64_t> &entry) {
            if (entry.second > frameCount_)
                return false;
            assets_.releaseSceneData(entry.first);
            return true;
        });
        renderer_.drawFrame(assets_, frame);
    }

    void VisualEngine::setShadowMapSize(const uint32_t size) {
        renderer_.setShadowMapSize(size);
    }

    void VisualEngine::setRenderScale(const float scale) {
        renderer_.setRenderScale(scale);
    }

    void VisualEngine::setViewportExtent(const std::optional<vk::Extent2D> extent) {
        renderer_.setViewportExtent(extent);
    }

    std::optional<vk::Extent2D> VisualEngine::getViewportExtent() const {
        return renderer_.getViewportExtent();
    }

    void VisualEngine::setOverlay(OverlayRecorder recorder) {
        renderer_.setOverlay(std::move(recorder));
    }

    void VisualEngine::invalidateTemporalHistory() noexcept {
        renderer_.invalidateTemporalHistory();
    }

    CapturedImage VisualEngine::captureViewport() {
        if (!initialized_)
            throw std::logic_error("initialize VisualEngine before capturing the viewport");
        return renderer_.captureViewport();
    }

    vk::Format VisualEngine::getWindowColorFormat() const {
        return swapchain_.getFormat();
    }

    GpuHandles VisualEngine::gpuHandles() const {
        if (!initialized_)
            throw std::logic_error("initialize VisualEngine before asking for its GPU handles");
        return {
            // Device::createInstance asks for 1.3; dynamic rendering is core there.
            .apiVersion = VK_API_VERSION_1_3,
            .instance = *device_.getInstance(),
            .physicalDevice = *device_.getPhysicalDevice(),
            .device = *device_.getDevice(),
            .graphicsQueueFamily = device_.findGraphicsQueueFamilyIndex(),
            .graphicsQueue = *device_.getQueue(),
            .swapchainImageCount = swapchain_.getImageCount(),
            .windowColorFormat = swapchain_.getFormat(),
            .getInstanceProcAddr = getVulkanProcAddr(),
        };
    }

    void VisualEngine::waitIdle() const {
        if (initialized_)
            device_.getDevice().waitIdle();
    }
}
