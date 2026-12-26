#ifndef YORK_VISUAL_PARTICLE_RENDERER_HXX
#define YORK_VISUAL_PARTICLE_RENDERER_HXX

#include <array>
#include <cstdint>

#include <vulkan/vulkan_raii.hpp>

#include "render/device.hxx"
#include "render/render_frame.hxx"
#include "render/render_pipeline.hxx"

namespace york::render {
    // RenderFrame::particles and ribbons, over the finished scene and its fog.
    class ParticleRenderer {
    public:
        ParticleRenderer(Device &device, const RenderPipeline &pipeline);

        // Inside the scene's last pass: its colour attached, its depth attached
        // read-only (and read here, so a particle fades into a surface).
        void record(vk::raii::CommandBuffer &commandBuffer, uint32_t slotIndex, const RenderFrame &frame,
                    vk::Extent2D extent, vk::ImageView depthView, vk::DescriptorSet frameSet);

    private:
        static constexpr uint32_t kSlots = 4;
        struct Buffer {
            vk::raii::DeviceMemory memory{nullptr};
            vk::raii::Buffer buffer{nullptr};
            void *mapped{};
            vk::DeviceSize capacity{};
        };
        struct Slot {
            Buffer sprites, ribbons;
            vk::raii::DescriptorSet depthSet{nullptr};
        };
        [[nodiscard]] vk::raii::Pipeline build(bool ribbons) const;
        void reserve(Buffer &buffer, vk::DeviceSize bytes) const;

        Device &device_;
        const RenderPipeline &pipeline_;
        vk::raii::Sampler sampler_{nullptr};
        vk::raii::DescriptorSetLayout depthLayout_{nullptr};
        vk::raii::DescriptorPool pool_{nullptr};
        vk::raii::PipelineLayout layout_{nullptr};
        vk::raii::Pipeline sprites_{nullptr};
        vk::raii::Pipeline ribbons_{nullptr};
        std::array<Slot, kSlots> slots_;
    };
}

#endif // YORK_VISUAL_PARTICLE_RENDERER_HXX
