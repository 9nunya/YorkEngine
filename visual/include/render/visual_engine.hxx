#ifndef YORK_VISUAL_ENGINE_HXX
#define YORK_VISUAL_ENGINE_HXX

#include "platform/window.hxx"
#include "render/render_frame.hxx"
#include "render/render_pipeline.hxx"
#include "render/renderer.hxx"
#include "render/swapchain.hxx"
#include "render/visual_assets.hxx"
#include "types/scene_data.hxx"

namespace york::render {
    // Owns the GPU rendering runtime and uploaded visual assets. The host owns
    // the window and supplies a borrowed frame snapshot each call.
    class VisualEngine {
    public:
        explicit VisualEngine(platform::Window &window);
        ~VisualEngine();

        VisualEngine(const VisualEngine &) = delete;
        VisualEngine &operator=(const VisualEngine &) = delete;

        void setForwardShaderProgram(const ShaderProgramSpec &spec);
        void setShaderDirectory(std::filesystem::path directory);
        void initialize();
        [[nodiscard]] SceneAssetHandles loadSceneData(const types::VisualAssetBundle &data);
        void renderFrame(const RenderFrame &frame);

        // Render-to-texture for hosts that composite the scene themselves (the
        // editor viewport panel). nullopt, the default, draws straight into the
        // window. See Renderer::setViewportExtent.
        void setViewportExtent(std::optional<vk::Extent2D> extent);
        [[nodiscard]] std::optional<vk::Extent2D> getViewportExtent() const;
        // Records the host's UI into the window pass in offscreen mode.
        void setOverlay(OverlayRecorder recorder);
        [[nodiscard]] CapturedImage captureViewport();
        // Colour format of the window pass; overlay pipelines are built for it.
        [[nodiscard]] vk::Format getWindowColorFormat() const;

    private:
        platform::Window &window_;
        Device device_;
        types::UniformRegistry uniformRegistry_{};
        RenderPipeline pipeline_;
        Swapchain swapchain_;
        VisualAssets assets_;
        Renderer renderer_;
        bool initializationAttempted_{false};
        bool initialized_{false};
    };
}

#endif // YORK_VISUAL_ENGINE_HXX
