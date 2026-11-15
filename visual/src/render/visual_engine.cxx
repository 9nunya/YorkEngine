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

    void VisualEngine::renderFrame(const RenderFrame &frame) {
        if (!initialized_)
            throw std::logic_error("initialize VisualEngine before rendering");
        const auto [width, height] = window_.framebufferSize();
        if (width <= 0 || height <= 0)
            return;
        if (window_.consumeResize())
            renderer_.recreate();
        renderer_.drawFrame(assets_, frame);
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

    CapturedImage VisualEngine::captureViewport() {
        if (!initialized_)
            throw std::logic_error("initialize VisualEngine before capturing the viewport");
        return renderer_.captureViewport();
    }

    vk::Format VisualEngine::getWindowColorFormat() const {
        return swapchain_.getFormat();
    }
}
