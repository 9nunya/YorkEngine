#ifndef YORK_UI_UI_CONTEXT_HXX
#define YORK_UI_UI_CONTEXT_HXX

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "platform/window.hxx"
#include "render/visual_engine.hxx"

#include <imgui.h>

namespace york::ui {
    // A CPU image uploaded for ImGui::Image (asset previews). Released when
    // the last handle goes; release waits for the GPU to finish with it.
    struct UiImage {
        ImTextureData *texture{};
        int width{};
        int height{};
        [[nodiscard]] ImTextureRef ref() const { return ImTextureRef{texture->GetTexID()}; }
    };

    struct UiConfig {
        // Per-user dock layout (D3: never stored in a project). Empty keeps
        // the layout in memory only, which is what tests want.
        std::filesystem::path layoutFile;
        // Folder with IBMPlexSans-Regular/SemiBold.ttf and IBMPlexMono-Regular.ttf
        // (D10). Missing files fall back to ImGui's built-in font.
        std::filesystem::path fontDirectory;
    };

    // Reusable UI runtime (D2): the ImGui context, its GLFW + Vulkan backends,
    // the theme and the dockspace. Knows nothing about Engine or projects.
    //
    // Frame order: beginFrame(), build panels, endFrame(), then render the
    // VisualEngine frame. The UI is recorded into the window pass through the
    // VisualEngine overlay hook, which also puts the engine in offscreen mode.
    class UiContext {
    public:
        UiContext(platform::Window &window, render::VisualEngine &visualEngine, UiConfig config = {});
        ~UiContext();

        UiContext(const UiContext &) = delete;
        UiContext &operator=(const UiContext &) = delete;

        void beginFrame();
        void endFrame();

        // Creates this frame's dockspace in the given screen rectangle (the
        // host keeps its menu, ribbon and status bar outside it). Call once
        // per frame after beginFrame().
        ImGuiID dockspace(ImVec2 position, ImVec2 size);
        // Dockspace over the whole window, for hosts without fixed chrome.
        ImGuiID dockspaceOverViewport();
        [[nodiscard]] ImGuiID dockspaceId() const noexcept { return dockspaceId_; }

        // Draws the scene image at `size` (points) inside the current window
        // and resizes the offscreen target to the matching pixel count. A
        // frame that never calls this hides the scene (zero-area target).
        void sceneViewport(ImVec2 size);

        // True while ImGui owns the mouse or keyboard; the host keeps game
        // input quiet in that case (D4 input routing). The scene viewport
        // counts as game territory: hovering the image frees the mouse,
        // focusing its panel frees the keyboard. Valid after the frame's
        // sceneViewport call.
        // Plex Mono for code and data surfaces; the UI font if not loaded.
        [[nodiscard]] ImFont *monoFont() const noexcept { return monoFont_ ? monoFont_ : ImGui::GetFont(); }
        [[nodiscard]] ImFont *boldFont() const noexcept { return boldFont_ ? boldFont_ : ImGui::GetFont(); }

        // Uploads RGBA8 pixels (width * height * 4 bytes).
        [[nodiscard]] std::shared_ptr<UiImage> createImage(const unsigned char *rgba, int width, int height);

        [[nodiscard]] bool wantsMouse() const;
        [[nodiscard]] bool wantsKeyboard() const;

    private:
        void recordOverlay(vk::raii::CommandBuffer &commandBuffer, const render::OverlayContext &context);
        [[nodiscard]] VkDescriptorSet viewportDescriptor(uint32_t frameIndex,
                                                        const std::optional<render::ViewportImage> &image);

        // One registered ImGui texture per renderer frame slot, matched to
        // the target generation it was made from.
        struct ViewportDescriptor {
            uint64_t generation{};
            VkDescriptorSet set{VK_NULL_HANDLE};
        };

        platform::Window &window_;
        render::VisualEngine &visualEngine_;
        std::string layoutFile_;
        vk::Format windowColorFormat_{};
        ImGuiContext *context_{};
        ImFont *monoFont_{};
        ImFont *boldFont_{};
        bool glfwInitialized_{};
        bool vulkanInitialized_{};
        bool frameOpen_{};
        bool viewportDrawn_{};
        bool viewportFocused_{};
        bool viewportHovered_{};
        ImGuiID dockspaceId_{};
        std::vector<ViewportDescriptor> viewportDescriptors_;
    };
}

#endif // YORK_UI_UI_CONTEXT_HXX
