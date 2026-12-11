#ifndef YORK_FLUID_RENDERER_HXX
#define YORK_FLUID_RENDERER_HXX

#include <array>
#include <cstdint>

#include <glm/glm.hpp>

#include "render/device.hxx"
#include "render/render_frame.hxx"
#include "render/render_pipeline.hxx"

namespace york::render {
    // Screen-space liquid surfaces (RenderFrame::fluids), drawn over the
    // scene after its transparent pass and before post processing. Per
    // liquid:
    //   1. depth      every particle splatted as a sphere impostor; the depth
    //                 test keeps the nearest front, its distance goes to an
    //                 R32F target (no float blending needed)
    //   2. thickness  the same particles, their chord lengths added (R16F)
    //   3. smooth     a separable bilateral filter over the distance: the
    //                 drops' bumps melt into one surface, separate sheets
    //                 keep their edges
    //   4. composite  normals from the smoothed depth; refraction of the
    //                 scene, Beer-Lambert absorption by thickness, diffuse
    //                 for opaque liquids, Fresnel sky reflection and a sun
    //                 highlight, written into the HDR scene image
    // Every pass is scissored to the part of the screen the liquid covers.
    // The drops' shadows, when a liquid casts them, come from the instanced
    // drop meshes (their batches are shadowOnly).
    //
    // Its stains (liquid lying on surfaces) are drawn earlier, onto the
    // opaque scene before the fog (recordStains), per liquid:
    //   1. film       each stain's box; the opaque surface under each pixel
    //                 (from the depth) taken into the stain's space, and its
    //                 seeded outline's film thickness, the deepest kept (RGBA16F)
    //   2. composite  the film shaded over the surface: soaking, absorption,
    //                 drying to a residue, a meniscus normal for the sky's
    //                 reflection and a shadowed sun highlight
    class FluidRenderer {
    public:
        static constexpr uint32_t kSlots = 2;

        FluidRenderer(Device &device, const RenderPipeline &pipeline);
        ~FluidRenderer();

        FluidRenderer(const FluidRenderer &) = delete;
        FluidRenderer &operator=(const FluidRenderer &) = delete;

        // Draws the frame's liquids into `sceneImage`. On entry and on exit
        // the scene image is COLOR_ATTACHMENT_OPTIMAL and the depth is
        // DEPTH_STENCIL_READ_ONLY_OPTIMAL. Only after the slot's fence (its
        // images and buffer may be remade). Does nothing without liquids.
        void record(vk::raii::CommandBuffer &commandBuffer, uint32_t slot, const RenderFrame &frame,
                    vk::Image sceneImage, vk::Extent2D extent, vk::ImageView sceneView, vk::ImageView depthView,
                    vk::ImageView skyMap, vk::Sampler skySampler);
        // Draws the frame's stains onto the opaque scene (`frameSet`: the
        // renderer's set 0, for the camera, the sun's shadow and the sky).
        // Same layouts on entry and exit as record(). Called every frame,
        // before record().
        void recordStains(vk::raii::CommandBuffer &commandBuffer, uint32_t slot, const RenderFrame &frame,
                          vk::Image sceneImage, vk::Extent2D extent, vk::ImageView sceneView, vk::ImageView depthView,
                          vk::DescriptorSet frameSet, vk::ImageView skyMap, vk::Sampler skySampler);

    private:
        struct Image {
            vk::raii::DeviceMemory memory{nullptr};
            vk::raii::Image image{nullptr};
            vk::raii::ImageView view{nullptr};
        };
        struct Buffer {
            vk::raii::DeviceMemory memory{nullptr};
            vk::raii::Buffer buffer{nullptr};
            void *mapped{};
            vk::DeviceSize capacity{};
        };
        struct Slot {
            vk::Extent2D extent{};
            Image distance;   // R32F forward distance of the nearest front (0 = none)
            Image depth;      // D32 for the splat's depth test
            Image thickness;  // R16F metres looked through
            Image smoothA;    // R32F filtered across
            Image smoothB;    // R32F filtered down: the surface
            Image copy;       // the scene, for refraction
            Image film;       // RGBA16F stain film: thickness, thickness * dryness, coverage
            Buffer particles;
            Buffer stains;
            vk::raii::DescriptorSet splatSet{nullptr};
            vk::raii::DescriptorSet smoothASet{nullptr};
            vk::raii::DescriptorSet smoothBSet{nullptr};
            vk::raii::DescriptorSet compositeSet{nullptr};
            vk::raii::DescriptorSet stainSet{nullptr};
            vk::raii::DescriptorSet stainCompositeSet{nullptr};
            // Its images and sets are ready for this frame (once per frame:
            // a set must not change once a command buffer has bound it).
            bool prepared{false};
        };

        struct SplatConstants {
            glm::mat4 view{1.0f};
            glm::mat4 projection{1.0f};
            glm::vec4 params{0.0f};
        };
        static_assert(sizeof(SplatConstants) == 144);
        struct SmoothConstants {
            glm::vec4 step{0.0f};
            glm::vec4 params{0.0f};
        };
        struct CompositeConstants {
            glm::vec4 projection{0.0f};
            glm::vec4 viewToWorld0{0.0f};
            glm::vec4 viewToWorld1{0.0f};
            glm::vec4 viewToWorld2{0.0f};
            glm::vec4 sun{0.0f};
            glm::vec4 sunColor{0.0f};
            glm::vec4 absorption{0.0f};
            glm::vec4 albedo{0.0f};
            glm::vec4 params{0.0f};
            glm::vec4 ambient{0.0f};
            glm::vec4 copied{0.0f, 0.0f, 1.0f, 1.0f};
        };
        static_assert(sizeof(CompositeConstants) == 176);
        struct StainConstants {
            glm::vec4 params{0.0f};
        };
        struct StainCompositeConstants {
            glm::vec4 absorption{0.0f};
            glm::vec4 albedo{0.0f};
            glm::vec4 dried{0.0f};
            glm::vec4 params{0.0f};
            glm::vec4 sun{0.0f};
            glm::vec4 sunColor{0.0f};
            glm::vec4 ambient{0.0f};
        };
        static_assert(sizeof(StainCompositeConstants) == 112);

        void createLayouts();
        void createPipelines();
        [[nodiscard]] vk::raii::Pipeline buildSplat(const char *fragment, vk::Format format, bool depthTest,
                                                    bool additive) const;
        [[nodiscard]] vk::raii::Pipeline buildFullscreen(const char *fragment, vk::Format format,
                                                         const vk::raii::PipelineLayout &layout) const;
        [[nodiscard]] vk::raii::Pipeline buildStain() const;
        [[nodiscard]] Image createImage(vk::Extent2D extent, vk::Format format, vk::ImageUsageFlags usage,
                                        vk::ImageAspectFlags aspect) const;
        void rebuild(Slot &slot, vk::Extent2D extent);
        void reserve(Buffer &buffer, vk::DeviceSize bytes) const;
        void writeSets(Slot &slot, vk::ImageView depthView, vk::ImageView skyMap, vk::Sampler skySampler);
        // The slot's images sized for `extent` and its sets written, once a frame.
        Slot &prepare(uint32_t slotIndex, vk::Extent2D extent, vk::ImageView depthView, vk::ImageView skyMap,
                      vk::Sampler skySampler);
        // The light the composites shade with: the sky's sun when there is
        // a sky, else the first directional light.
        static void sunlight(const RenderFrame &frame, glm::vec4 &sun, glm::vec4 &sunColor, glm::vec4 &ambient);

        Device &device_;
        const RenderPipeline &pipeline_;
        vk::raii::Sampler nearest_{nullptr};
        vk::raii::Sampler linear_{nullptr};
        vk::raii::DescriptorSetLayout singleLayout_{nullptr};
        vk::raii::DescriptorSetLayout compositeLayout_{nullptr};
        vk::raii::DescriptorSetLayout stainCompositeSetLayout_{nullptr};
        vk::raii::PipelineLayout stainLayout_{nullptr};
        vk::raii::PipelineLayout stainCompositeLayout_{nullptr};
        vk::raii::Pipeline stainPipeline_{nullptr};
        vk::raii::Pipeline stainCompositePipeline_{nullptr};
        vk::raii::DescriptorPool pool_{nullptr};
        vk::raii::PipelineLayout splatLayout_{nullptr};
        vk::raii::PipelineLayout smoothLayout_{nullptr};
        vk::raii::PipelineLayout compositePipelineLayout_{nullptr};
        vk::raii::Pipeline depthPipeline_{nullptr};
        vk::raii::Pipeline thicknessPipeline_{nullptr};
        vk::raii::Pipeline smoothPipeline_{nullptr};
        vk::raii::Pipeline compositePipeline_{nullptr};
        std::array<Slot, kSlots> slots_{};
    };
}

#endif // YORK_FLUID_RENDERER_HXX
