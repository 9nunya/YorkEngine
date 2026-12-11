#ifndef YORK_SCREEN_EFFECTS_HXX
#define YORK_SCREEN_EFFECTS_HXX

#include <array>
#include <cstdint>
#include <span>

#include "render/device.hxx"
#include "render/render_frame.hxx"
#include "render/render_pipeline.hxx"

namespace york::render {
    // Full-screen effects drawn over the finished scene, in the image the
    // scene went to (a window image or a viewport target), so the editor's
    // viewport shows them as well as the standalone player.
    //
    // Vignettes: the scene is copied down three times (1/2, 1/4, 1/8 size)
    // with linear blits, which is a cheap wide blur, and each vignette is one
    // blended triangle that mixes that blurred copy and its colour in toward
    // the edges. Without copyable images (or a blittable format) the blur is
    // left out and the tint still draws.
    class ScreenEffects {
    public:
        static constexpr uint32_t kSlots = 2;

        ScreenEffects(Device &device, const RenderPipeline &pipeline);
        ~ScreenEffects();

        ScreenEffects(const ScreenEffects &) = delete;
        ScreenEffects &operator=(const ScreenEffects &) = delete;

        // Records the effects for frame slot `slot`. The colour image is in
        // COLOR_ATTACHMENT_OPTIMAL before and after. The caller has waited for
        // the slot's previous submission, so its images may be rebuilt.
        void record(vk::raii::CommandBuffer &commandBuffer, uint32_t slot,
                    vk::Image colorImage, vk::ImageView colorView, vk::Extent2D extent,
                    bool colorIsTransferSource, std::span<const ScreenVignette> vignettes);

    private:
        struct Level {
            vk::Extent2D extent;
            vk::raii::DeviceMemory memory{nullptr};
            vk::raii::Image image{nullptr};
            vk::raii::ImageView view{nullptr};
        };
        struct Slot {
            vk::Extent2D extent{};
            std::array<Level, 3> levels;
            vk::raii::DescriptorSet descriptorSet{nullptr};
            // The smallest level is sampled; its layout is only valid once it
            // has been written (or explicitly initialised).
            bool initialised{false};
        };

        void createPipeline();
        void rebuildSlot(Slot &slot, vk::Extent2D extent);

        Device &device_;
        const RenderPipeline &pipeline_;
        vk::Format format_{};
        bool canBlit_{false};
        vk::raii::DescriptorSetLayout setLayout_{nullptr};
        vk::raii::PipelineLayout layout_{nullptr};
        vk::raii::Pipeline vignettePipeline_{nullptr};
        vk::raii::DescriptorPool descriptorPool_{nullptr};
        vk::raii::Sampler sampler_{nullptr};
        std::array<Slot, kSlots> slots_;
    };
}

#endif // YORK_SCREEN_EFFECTS_HXX
