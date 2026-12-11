#ifndef YORK_UI_OVERLAY_HXX
#define YORK_UI_OVERLAY_HXX

#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "render/device.hxx"
#include "render/render_pipeline.hxx"
#include "types/ui_draw.hxx"
#include "util/vulkan.hxx"

namespace york::render {
    // Draws the engine's 2D UI (types::UiDrawData) over the finished scene
    // and its screen effects, in the image the scene went to.
    //
    // Textures live here by the id the UI layer gave them; id 0 is a built-in
    // white texel. An upload for a known id builds a new image and retires the
    // old one, which is destroyed once no frame slot can still sample it.
    // Vertex, index and staging memory is per frame slot and grows on demand.
    class UiOverlay {
    public:
        static constexpr uint32_t kSlots = 2;

        UiOverlay(Device &device, const RenderPipeline &pipeline);
        ~UiOverlay();

        UiOverlay(const UiOverlay &) = delete;
        UiOverlay &operator=(const UiOverlay &) = delete;

        // Takes the frame's texture uploads and releases. Called before the
        // renderer may skip the frame (a swapchain rebuild), so no upload is
        // lost: pending pixels go to the GPU with the next recorded frame.
        void stage(const types::UiDrawData &data);

        // Records the pending uploads and the draw for frame slot `slot`. The
        // colour image is in COLOR_ATTACHMENT_OPTIMAL before and after. The
        // caller has waited for the slot's previous submission. A null or
        // empty `data` still uploads and retires textures.
        void record(vk::raii::CommandBuffer &commandBuffer, uint32_t slot, vk::ImageView colorView,
                    vk::Extent2D extent, const types::UiDrawData *data);

    private:
        struct Texture {
            vk::raii::DeviceMemory memory{nullptr};
            vk::raii::Image image{nullptr};
            vk::raii::ImageView view{nullptr};
            vk::raii::DescriptorSet descriptorSet{nullptr};
        };
        struct PendingUpload {
            std::shared_ptr<Texture> texture;
            uint32_t width{};
            uint32_t height{};
            std::vector<std::uint8_t> pixels;
        };
        struct Retired {
            std::shared_ptr<Texture> texture;
            // Slots that may still have a submission sampling it.
            std::array<bool, kSlots> inUse{};
        };
        struct HostBuffer {
            util::vulkan::BufferAllocation allocation;
            vk::DeviceSize capacity{};
            void *mapped{};
        };
        struct Slot {
            HostBuffer vertices;
            HostBuffer indices;
            HostBuffer staging;
        };

        void createPipeline();
        [[nodiscard]] std::shared_ptr<Texture> createTexture(uint32_t width, uint32_t height, bool srgb);
        void retire(uint32_t id);
        void reserve(HostBuffer &buffer, vk::DeviceSize size, vk::BufferUsageFlags usage);
        void recordUploads(vk::raii::CommandBuffer &commandBuffer, Slot &slot);

        Device &device_;
        const RenderPipeline &pipeline_;
        vk::Format format_{};
        bool available_{false};
        vk::raii::DescriptorSetLayout setLayout_{nullptr};
        vk::raii::PipelineLayout layout_{nullptr};
        vk::raii::Pipeline pipelineHandle_{nullptr};
        vk::raii::Sampler sampler_{nullptr};
        // Declared before every Texture holder: a set frees itself into its pool.
        std::vector<vk::raii::DescriptorPool> pools_;
        std::array<Slot, kSlots> slots_;
        std::unordered_map<uint32_t, std::shared_ptr<Texture>> textures_;
        std::vector<PendingUpload> pending_;
        std::vector<Retired> retired_;
    };
}

#endif // YORK_UI_OVERLAY_HXX
