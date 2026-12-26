#include "render/visual_engine.hxx"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#include "platform/boot_timeline.hxx"
#include "platform/crash_report.hxx"
#include "render/gpu_markers.hxx"
#include "render/vulkan_loader.hxx"
#include "util/logger.hxx"

namespace york::render {
    VisualEngine::VisualEngine(platform::Window &window)
        : window_{&window}, device_{window}, pipeline_{device_, uniformRegistry_},
          swapchain_{device_}, assets_{device_, pipeline_},
          renderer_{device_, swapchain_, pipeline_, uniformRegistry_} {}

    VisualEngine::VisualEngine(const vk::Extent2D captureExtent)
        : pipeline_{device_, uniformRegistry_}, swapchain_{device_}, assets_{device_, pipeline_},
          renderer_{device_, swapchain_, pipeline_, uniformRegistry_} {
        if (captureExtent.width == 0 || captureExtent.height == 0)
            throw std::invalid_argument("windowless render extent is empty");
        renderer_.setViewportExtent(captureExtent);
    }

    VisualEngine::~VisualEngine() = default;

    void VisualEngine::setForwardShaderProgram(const ShaderProgramSpec &spec) {
        if (initializationAttempted_)
            throw std::logic_error("forward shader program must be configured before initialization");
        pipeline_.setProgram(spec);
    }

    void VisualEngine::setShaderProvider(std::function<std::optional<std::vector<uint32_t>>(std::string_view)> provider) {
        if (initializationAttempted_)
            throw std::logic_error("shader provider must be configured before initialization");
        // YORK_SHADER_DIR=<folder of name.spv>: these instead of the packed ones,
        // to try a shader on a machine without sending it a whole new package.
        if (const char *folder = std::getenv("YORK_SHADER_DIR"); folder != nullptr && *folder != 0)
            provider = [packed = std::move(provider), root = std::filesystem::path{folder}](const std::string_view name)
                -> std::optional<std::vector<uint32_t>> {
                std::ifstream file{root / (std::string{name} + ".spv"), std::ios::binary | std::ios::ate};
                if (!file)
                    return packed(name);
                std::vector<uint32_t> words(static_cast<std::size_t>(file.tellg()) / sizeof(uint32_t));
                file.seekg(0);
                file.read(reinterpret_cast<char *>(words.data()), static_cast<std::streamsize>(words.size() * sizeof(uint32_t)));
                return words;
            };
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

        namespace boot = platform::boot;
        boot::mark("renderer: begin");
        initializeVulkanLoader();
        device_.initialize();
        boot::mark("renderer: device + surface");
        uniformRegistry_.registerUniformBuffer<FrameUniforms>({
            .binding = 0,
            .stage = ShaderStage::VertexAndFragment,
        });
        // Swapchain first: it only needs the colour format, and once it exists
        // the window can show a flat colour instead of an undrawn surface for the
        // seconds the shaders and pipelines take.
        pipeline_.prepareFormats();
        if (window_ != nullptr) {
            swapchain_.initialize(pipeline_.getColorFormat());
            boot::mark("renderer: swapchain");
            swapchain_.presentClear({0.010f, 0.010f, 0.014f, 1.0f});
            boot::mark("renderer: first frame presented (clear)");
        }
        pipeline_.initialize();
        boot::mark("renderer: forward pipeline (shaders)");
        assets_.initialize();
        boot::mark("renderer: asset store");
        renderer_.initialize();
        boot::mark("renderer: passes (post, shadows, sky, ui)");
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
        device_.collectUploads();
        // Before anything below can skip the frame, so no liquid is lost.
        if (frame.liquid != nullptr)
            renderer_.applyLiquid(*frame.liquid);
        if (window_ != nullptr) {
            const auto [width, height] = window_->framebufferSize();
            if (width <= 0 || height <= 0)
                return;
            if (window_->consumeResize())
                renderer_.recreate();
        }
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
        try {
            renderer_.drawFrame(assets_, frame);
        } catch (const vk::DeviceLostError &) {
            reportReset();
            throw;
        }
    }

    void VisualEngine::reportReset() const {
        std::string passes;
        try {
            passes = gpu_markers::lastPasses(device_.getQueue());
        } catch (const std::exception &) {
        }
        platform::reportCrash("the driver reset the GPU" + (passes.empty() ? passes : ": it " + passes));
    }

    void VisualEngine::waitForFrameSlot() const {
        if (!initialized_)
            return;
        // Where a reset is most often noticed: the frame it ended is waited for here.
        try {
            renderer_.waitForFrameSlot();
        } catch (const vk::DeviceLostError &) {
            reportReset();
            throw;
        }
    }

    void VisualEngine::stepLiquid(const fluid::LiquidFrame &frame) {
        if (!initialized_)
            throw std::logic_error("initialize VisualEngine before stepping its liquid");
        renderer_.stepLiquid(frame);
    }

    void VisualEngine::setShadowMapSize(const uint32_t size) {
        renderer_.setShadowMapSize(size);
    }

    void VisualEngine::setLampShadowSize(const uint32_t size) {
        renderer_.setLampShadowSize(size);
    }

    void VisualEngine::setLodPixelError(const float pixels) {
        renderer_.setLodPixelError(pixels);
    }

    GpuRating VisualEngine::rateGpu() const {
        return initialized_ ? render::rateGpu(device_, pipeline_) : GpuRating{};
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
        return window_ ? swapchain_.getFormat() : pipeline_.getColorFormat();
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
            .windowColorFormat = getWindowColorFormat(),
            .getInstanceProcAddr = getVulkanProcAddr(),
        };
    }

    void VisualEngine::waitIdle() const {
        if (!initialized_)
            return;
        // A lost GPU uses nothing any more. After any other error it still might.
        try {
            device_.getDevice().waitIdle();
        } catch (const vk::DeviceLostError &) {
            LOG_WARN("the GPU was lost: there is nothing to wait for");
        }
    }
}
