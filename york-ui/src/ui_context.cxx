#include "ui/ui_context.hxx"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <system_error>

#include <ImGuizmo.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_vulkan.h>

#include "ui/theme.hxx"

namespace york::ui {
    namespace {
        // Stand-in texture ID for the scene image. The real descriptor depends
        // on which renderer frame slot records the UI, which is only known
        // inside the overlay pass, so draw commands carrying this ID are
        // patched there. Descriptor set handles never take this value.
        constexpr ImTextureID kSceneViewportTexture = ~static_cast<ImTextureID>(0) - 1;

        [[nodiscard]] bool isSrgb(const vk::Format format) {
            return format == vk::Format::eB8G8R8A8Srgb || format == vk::Format::eR8G8B8A8Srgb;
        }

        void reportVulkanResult(const VkResult result) {
            if (result != VK_SUCCESS)
                std::cerr << "york-ui: Vulkan call in the ImGui backend failed: "
                          << vk::to_string(static_cast<vk::Result>(result)) << '\n';
        }
    }

    UiContext::UiContext(platform::Window &window, render::VisualEngine &visualEngine, UiConfig config)
        : window_{window}, visualEngine_{visualEngine},
          layoutFile_{config.layoutFile.empty() ? std::string{} : config.layoutFile.string()} {
        const render::GpuHandles handles = visualEngine_.gpuHandles();
        windowColorFormat_ = handles.windowColorFormat;

        IMGUI_CHECKVERSION();
        context_ = ImGui::CreateContext();
        try {
            ImGuiIO &io = ImGui::GetIO();
            io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_DockingEnable;
            if (layoutFile_.empty()) {
                io.IniFilename = nullptr;
            } else {
                std::error_code error;
                std::filesystem::create_directories(config.layoutFile.parent_path(), error);
                if (error)
                    std::cerr << "york-ui: cannot create the layout directory, the layout will not persist: "
                              << error.message() << '\n';
                io.IniFilename = layoutFile_.c_str();
            }
            theme::apply(ImGui::GetStyle(), isSrgb(windowColorFormat_));
            if (!config.fontDirectory.empty()) {
                // 1.92 rasterises glyphs on demand at the display scale, so
                // one load per face covers every size and Retina.
                const auto load = [&](const char *file) -> ImFont * {
                    const std::filesystem::path path = config.fontDirectory / file;
                    std::error_code error;
                    if (!std::filesystem::is_regular_file(path, error))
                        return nullptr;
                    return io.Fonts->AddFontFromFileTTF(path.string().c_str(), 14.0f);
                };
                if (ImFont *sans = load("IBMPlexSans-Regular.ttf"))
                    io.FontDefault = sans;
                boldFont_ = load("IBMPlexSans-SemiBold.ttf");
                monoFont_ = load("IBMPlexMono-Regular.ttf");
            }

            // Callbacks are installed chained, so the engine's own GLFW input
            // callbacks keep receiving every event.
            if (!ImGui_ImplGlfw_InitForVulkan(window_.nativeHandle(), true))
                throw std::runtime_error("ImGui GLFW backend failed to initialize");
            glfwInitialized_ = true;

            // The program has no Vulkan prototypes (volk). Everything the
            // backend needs, device-level functions included, is reachable
            // through vkGetInstanceProcAddr on the engine's instance.
            const auto loader = [](const char *name, void *userData) -> PFN_vkVoidFunction {
                const auto &gpu = *static_cast<const render::GpuHandles *>(userData);
                return gpu.getInstanceProcAddr(static_cast<VkInstance>(gpu.instance), name);
            };
            if (!ImGui_ImplVulkan_LoadFunctions(handles.apiVersion, loader,
                                                const_cast<render::GpuHandles *>(&handles)))
                throw std::runtime_error("ImGui Vulkan backend could not load its functions");

            const auto colorFormat = static_cast<VkFormat>(windowColorFormat_);
            ImGui_ImplVulkan_InitInfo initInfo{};
            initInfo.ApiVersion = handles.apiVersion;
            initInfo.Instance = static_cast<VkInstance>(handles.instance);
            initInfo.PhysicalDevice = static_cast<VkPhysicalDevice>(handles.physicalDevice);
            initInfo.Device = static_cast<VkDevice>(handles.device);
            initInfo.QueueFamily = handles.graphicsQueueFamily;
            initInfo.Queue = static_cast<VkQueue>(handles.graphicsQueue);
            // Backend-owned pool: the font atlas plus a handful of user images.
            initInfo.DescriptorPoolSize = 64;
            initInfo.MinImageCount = std::max(2u, handles.swapchainImageCount);
            initInfo.ImageCount = std::max(2u, handles.swapchainImageCount);
            initInfo.UseDynamicRendering = true;
            initInfo.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
            // Matches Renderer::recordOverlayPass: one colour attachment in the
            // swapchain format, no depth.
            initInfo.PipelineInfoMain.PipelineRenderingCreateInfo = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                .colorAttachmentCount = 1,
                .pColorAttachmentFormats = &colorFormat,
            };
            initInfo.CheckVkResultFn = reportVulkanResult;
            if (!ImGui_ImplVulkan_Init(&initInfo))
                throw std::runtime_error("ImGui Vulkan backend failed to initialize");
            vulkanInitialized_ = true;
        } catch (...) {
            if (vulkanInitialized_)
                ImGui_ImplVulkan_Shutdown();
            if (glfwInitialized_)
                ImGui_ImplGlfw_Shutdown();
            ImGui::DestroyContext(context_);
            throw;
        }

        visualEngine_.setOverlay([this](vk::raii::CommandBuffer &commandBuffer,
                                        const render::OverlayContext &context) {
            recordOverlay(commandBuffer, context);
        });
        // Offscreen from the first frame; the viewport panel sizes it.
        visualEngine_.setViewportExtent(vk::Extent2D{0, 0});
    }

    UiContext::~UiContext() {
        // Nothing the backend made may be in flight when it is torn down.
        visualEngine_.waitIdle();
        visualEngine_.setOverlay({});
        visualEngine_.setViewportExtent(std::nullopt);
        ImGui::SetCurrentContext(context_);
        if (frameOpen_)
            ImGui::EndFrame();
        for (const ViewportDescriptor &descriptor : viewportDescriptors_)
            if (descriptor.set != VK_NULL_HANDLE)
                ImGui_ImplVulkan_RemoveTexture(descriptor.set);
        viewportDescriptors_.clear();
        if (vulkanInitialized_)
            ImGui_ImplVulkan_Shutdown();
        if (glfwInitialized_)
            ImGui_ImplGlfw_Shutdown();
        ImGui::DestroyContext(context_);
    }

    void UiContext::beginFrame() {
        if (frameOpen_)
            throw std::logic_error("UiContext::beginFrame called twice without endFrame");
        ImGui::SetCurrentContext(context_);
        ImGui_ImplVulkan_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();
        ImGuizmo::BeginFrame();
        frameOpen_ = true;
        viewportDrawn_ = false;
        viewportFocused_ = false;
        viewportHovered_ = false;
    }

    ImGuiID UiContext::dockspace(const ImVec2 position, const ImVec2 size) {
        ImGui::SetNextWindowPos(position);
        ImGui::SetNextWindowSize(size);
        ImGui::SetNextWindowViewport(ImGui::GetMainViewport()->ID);
        constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
            ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBringToFrontOnFocus |
            ImGuiWindowFlags_NoNavFocus | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoBackground |
            ImGuiWindowFlags_NoSavedSettings;
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::Begin("##YorkDockHost", nullptr, flags);
        ImGui::PopStyleVar(3);
        dockspaceId_ = ImGui::GetID("YorkDockspace");
        ImGui::DockSpace(dockspaceId_, {0.0f, 0.0f}, ImGuiDockNodeFlags_None);
        ImGui::End();
        return dockspaceId_;
    }

    ImGuiID UiContext::dockspaceOverViewport() {
        const ImGuiViewport *viewport = ImGui::GetMainViewport();
        return dockspace(viewport->WorkPos, viewport->WorkSize);
    }

    void UiContext::endFrame() {
        if (!frameOpen_)
            throw std::logic_error("UiContext::endFrame called without beginFrame");
        if (!viewportDrawn_)
            visualEngine_.setViewportExtent(vk::Extent2D{0, 0});
        ImGui::Render();
        frameOpen_ = false;
    }

    void UiContext::sceneViewport(const ImVec2 size) {
        if (!frameOpen_)
            throw std::logic_error("UiContext::sceneViewport called outside a frame");
        const ImVec2 scale = ImGui::GetIO().DisplayFramebufferScale;
        const auto width = static_cast<uint32_t>(std::max(0.0f, std::floor(size.x * scale.x)));
        const auto height = static_cast<uint32_t>(std::max(0.0f, std::floor(size.y * scale.y)));
        visualEngine_.setViewportExtent(vk::Extent2D{width, height});
        viewportDrawn_ = true;
        // A focused viewport panel hands the keyboard to the game even when
        // the image itself has no area this frame.
        viewportFocused_ = ImGui::IsWindowFocused();
        viewportHovered_ = false;
        if (width == 0 || height == 0)
            return;
        // The target is stored top row first, which is ImGui's UV origin.
        ImGui::Image(ImTextureRef{kSceneViewportTexture}, size);
        viewportHovered_ = ImGui::IsItemHovered();
    }

    std::shared_ptr<UiImage> UiContext::createImage(const unsigned char *rgba, const int width, const int height) {
        if (rgba == nullptr || width <= 0 || height <= 0)
            return nullptr;
        auto *texture = IM_NEW(ImTextureData)();
        texture->Create(ImTextureFormat_RGBA32, width, height);
        std::memcpy(texture->GetPixels(), rgba, static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4);
        texture->SetStatus(ImTextureStatus_WantCreate);
        // The backend uploads on its own command buffer and queue submit.
        ImGui_ImplVulkan_UpdateTexture(texture);
        auto *self = this;
        return {new UiImage{texture, width, height}, [self](UiImage *image) {
            self->visualEngine_.waitIdle();
            image->texture->SetStatus(ImTextureStatus_WantDestroy);
            ImGui_ImplVulkan_UpdateTexture(image->texture);
            image->texture->DestroyPixels();
            IM_DELETE(image->texture);
            delete image;
        }};
    }

    bool UiContext::wantsMouse() const {
        // Over the scene image the mouse belongs to the game / edit camera.
        return context_ != nullptr && ImGui::GetIO().WantCaptureMouse && !viewportHovered_;
    }

    bool UiContext::wantsKeyboard() const {
        // ImGui claims the keyboard for any focused window once keyboard
        // navigation is on; the viewport panel is the game's, though.
        return context_ != nullptr && ImGui::GetIO().WantCaptureKeyboard && !viewportFocused_;
    }

    VkDescriptorSet UiContext::viewportDescriptor(const uint32_t frameIndex,
                                                 const std::optional<render::ViewportImage> &image) {
        if (viewportDescriptors_.size() <= frameIndex)
            viewportDescriptors_.resize(frameIndex + 1);
        ViewportDescriptor &descriptor = viewportDescriptors_[frameIndex];

        const uint64_t generation = image ? image->generation : 0;
        if (descriptor.generation == generation && descriptor.set != VK_NULL_HANDLE)
            return descriptor.set;

        // The renderer only rebuilds a slot's target after waiting on that
        // slot's fence, and this descriptor was only ever used by that slot,
        // so the old set is no longer referenced by any in-flight frame.
        if (descriptor.set != VK_NULL_HANDLE)
            ImGui_ImplVulkan_RemoveTexture(descriptor.set);
        descriptor = {};
        if (!image)
            return VK_NULL_HANDLE;

        descriptor.generation = generation;
        descriptor.set = ImGui_ImplVulkan_AddTexture(static_cast<VkImageView>(image->view),
                                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        return descriptor.set;
    }

    void UiContext::recordOverlay(vk::raii::CommandBuffer &commandBuffer,
                                  const render::OverlayContext &context) {
        ImGui::SetCurrentContext(context_);
        ImDrawData *drawData = ImGui::GetDrawData();
        if (drawData == nullptr || !drawData->Valid)
            return;

        const VkDescriptorSet sceneSet = viewportDescriptor(context.frameIndex, context.viewport);
        for (ImDrawList *list : drawData->CmdLists) {
            for (ImDrawCmd &command : list->CmdBuffer) {
                if (command.UserCallback != nullptr || command.TexRef._TexData != nullptr ||
                    command.TexRef._TexID != kSceneViewportTexture)
                    continue;
                if (sceneSet != VK_NULL_HANDLE)
                    command.TexRef._TexID = reinterpret_cast<ImTextureID>(sceneSet);
                else
                    command.ElemCount = 0; // no image this frame: draw nothing
            }
        }

        ImGui_ImplVulkan_RenderDrawData(drawData, static_cast<VkCommandBuffer>(*commandBuffer));
    }
}
