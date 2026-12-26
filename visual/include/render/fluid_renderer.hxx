#ifndef YORK_FLUID_RENDERER_HXX
#define YORK_FLUID_RENDERER_HXX

#include <array>
#include <cstdint>
#include <memory>
#include <utility>

#include <glm/glm.hpp>

#include "compute/context.hxx"
#include "fluid/liquid_world.hxx"
#include "render/device.hxx"
#include "render/fluid_anisotropy.hxx"
#include "render/render_frame.hxx"
#include "render/render_pipeline.hxx"

namespace york::render {
    // Screen-space liquid surfaces (RenderFrame::fluids). Every frame the
    // particles go into a storage buffer (upload(), a per-slot ring entry;
    // the layout is FluidParticle, so a GPU solver can write it in place)
    // and a compute pre-pass (FluidAnisotropy, Yu & Turk 2013) turns each
    // into the ellipsoid it is drawn as: shaped by its neighbours (a stream
    // a filament, a sheet flat, a drop on its own round) and, on its own,
    // swept along its motion for the liquid's shutter time (a fast drop a
    // line). Every pass reads those ellipsoids by vertex pulling and
    // ray-casts them per pixel (fluid_impostor.glsl) for exact depth,
    // normals and chords. record() runs after the opaque
    // scene's lighting and before the fog, so the fog, depth of field and TAA
    // see the liquid through the scene depth it writes. Per liquid:
    //   1. depth      every drop's ellipsoid; the depth test keeps the
    //                 nearest front, its forward distance goes to RG32F with
    //                 the front drop's narrowest width on screen (m).
    //                 Tested against the opaque scene (its forward distance,
    //                 linearized once a frame into R32F).
    //   2. thickness  every drop's chord added up (R16F)
    //   3. filter     Truong & Yuksel's narrow-range filter (I3D 2018) on
    //                 the distance: two iterations of separable 1D passes
    //                 (across, down) with a world-sized kernel, bias
    //                 correction and dynamic depth ranges, then a 5x5 2D
    //                 clean-up. Drops within the range melt into one surface;
    //                 one in front of another keeps its curved edge. The
    //                 kernel narrows to the width of a thin drop (a filament
    //                 stays thin rather than becoming a round tube).
    //   4. composite  normals from the filtered distance, a confidence in
    //                 them (low on a tiny or thin footprint, at a depth
    //                 break), then the liquid lit like the scene
    //                 (fluid_shading.glsl: frame lights, sun shadow cascades,
    //                 sky reflection, Beer-Lambert absorption, refraction of
    //                 a copy of the scene, turbid scattering), written to the
    //                 HDR image and the scene depth.
    //   5. sprites    drops smaller than kSmallDropPixels that stand alone
    //   6. spray      a GPU liquid's spray droplets (FluidDraw::spray),
    //                 each a sphere swept along its motion (fluid_spray.vert)
    //                 (little surface round them) drawn as analytic lit
    //                 spheres with the same shading instead of the composite,
    //                 depth tested and written against the scene. Small drops
    //                 inside a pool stay part of its filtered surface.
    // Every pass is scissored to the part of the screen the liquid covers.
    // recordShadows() draws the drops of liquids that cast shadows into the
    // sun's two nearest cascades as their ellipsoids' outlines seen from it.
    //
    // Liquid lying on surfaces is drawn earlier, onto the opaque scene
    // before the fog (recordSurface), per liquid:
    //   1. film       its pools and films in the GPU surface layer
    //                 (fluid_pool.frag: the layer's cells under each pixel's
    //                 opaque surface, interpolated), and each of its wall
    //                 runs' boxes (the opaque surface taken into the run's
    //                 space, its seeded outline's film thickness), the
    //                 deepest kept (RGBA16F)
    //   2. composite  the film shaded over the surface: soaking, absorption,
    //                 drying to a residue, a meniscus normal for the sky's
    //                 reflection and a shadowed sun highlight
    class FluidRenderer {
    public:
        static constexpr uint32_t kSlots = 2;
        // Isolated drops whose radius covers fewer pixels than this are
        // sprites, not part of the filtered surface.
        static constexpr float kSmallDropPixels = 2.0f;
        // The longest semi-axis a drop is ever drawn with, in its radii
        // (FluidDraw::maxStretch is clamped to it).
        static constexpr float kMaxStretch = 24.0f;

        FluidRenderer(Device &device, const RenderPipeline &pipeline);
        ~FluidRenderer();

        FluidRenderer(const FluidRenderer &) = delete;
        FluidRenderer &operator=(const FluidRenderer &) = delete;

        // The compute context its pre-pass runs on (a GPU liquid shares it).
        [[nodiscard]] compute::Context &compute() noexcept { return *compute_; }
        // Starts the slot's compute frame (frees its descriptor sets from the
        // last time round). Once a frame, after the slot's fence, before a
        // GPU liquid records into the frame and before upload().
        void beginCompute(uint32_t slot);
        // Copies the frame's particles into this slot's storage buffer (or,
        // with FluidDraws of a GPU liquid, binds `gpu`'s particle buffer,
        // which its record() earlier in the command buffer has filled),
        // records the anisotropy pre-pass into `commandBuffer` (outside any
        // rendering) and points the slot's set at both. Once a frame, after
        // beginCompute() and before recordShadows() or record().
        void upload(vk::raii::CommandBuffer &commandBuffer, uint32_t slot, const RenderFrame &frame,
                    const fluid::LiquidWorld *gpu = nullptr);
        // Inside the shadow pass's rendering, after the scene's casters:
        // the drops of every liquid that casts shadows into `cascade`, with
        // its viewport and scissor already set. Rebinds its own pipeline.
        void recordShadows(vk::raii::CommandBuffer &commandBuffer, uint32_t slot, const RenderFrame &frame,
                           vk::DescriptorSet frameSet, const glm::mat4 &cascadeViewProj, glm::vec3 towardLight);
        // Draws the frame's liquids into `sceneImage` and `depthImage`. On
        // entry and on exit the scene image is COLOR_ATTACHMENT_OPTIMAL and
        // the depth DEPTH_STENCIL_READ_ONLY_OPTIMAL (it is written in
        // between). `frameSet`: the renderer's set 0. Does nothing without
        // particles.
        void record(vk::raii::CommandBuffer &commandBuffer, uint32_t slot, const RenderFrame &frame,
                    vk::Image sceneImage, vk::Extent2D extent, vk::ImageView sceneView, vk::Image depthImage,
                    vk::ImageView depthView, vk::DescriptorSet frameSet, vk::ImageView skyMap,
                    vk::Sampler skySampler);
        // Draws the liquid lying on surfaces onto the opaque scene: `gpu`'s
        // surface layer (its cells, which its record() earlier in the
        // command buffer has stepped) and the frame's wall runs (`frameSet`:
        // the renderer's set 0, for the camera, the sun's shadow and the
        // sky). Same layouts on entry and exit as record(). Called every
        // frame, before record().
        void recordSurface(vk::raii::CommandBuffer &commandBuffer, uint32_t slot, const RenderFrame &frame,
                           vk::Image sceneImage, vk::Extent2D extent, vk::ImageView sceneView, vk::ImageView depthView,
                           vk::DescriptorSet frameSet, vk::ImageView skyMap, vk::Sampler skySampler,
                           const fluid::LiquidWorld *gpu);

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
            Image opaque;     // R32F forward distance of the opaque scene
            Image distance;   // RG32F forward distance of the nearest front (0 = none), its width (m)
            Image depth;      // D32 for the splat's depth test
            Image thickness;  // R16F metres looked through
            Image smoothA;    // RG32F filter ping
            Image smoothB;    // RG32F filter pong
            Image copy;       // the scene, for refraction
            Image film;       // RGBA16F stain film: thickness, thickness * dryness, coverage
            compute::Buffer particles;  // FluidParticle per drop, every liquid's in turn (mapped)
            compute::Buffer ellipsoids; // FluidEllipsoid per drop (the pre-pass writes it)
            std::unique_ptr<FluidAnisotropy> anisotropy;
            Buffer stains;
            Buffer sheets;
            Buffer segments; // every liquid's threads in turn, then every liquid's trails
            vk::raii::DescriptorSet particleSet{nullptr};
            vk::raii::DescriptorSet sceneDepthSet{nullptr};
            vk::raii::DescriptorSet opaqueSet{nullptr};
            vk::raii::DescriptorSet distanceSet{nullptr};
            vk::raii::DescriptorSet smoothASet{nullptr};
            vk::raii::DescriptorSet smoothBSet{nullptr};
            vk::raii::DescriptorSet compositeSet{nullptr};
            vk::raii::DescriptorSet stainCompositeSet{nullptr};
            vk::raii::DescriptorSet surfaceSet{nullptr}; // the surface layer's cells
            vk::raii::DescriptorSet spraySet{nullptr}; // the GPU liquid's spray droplets (particle layout)
            // Its images and sets are ready for this frame (once per frame:
            // a set must not change once a command buffer has bound it).
            bool prepared{false};
            // The particle buffer holds this frame's particles.
            bool uploaded{false};
            bool segmentsUploaded{false};
            // They are a GPU liquid's: drawn from `draws` (its draw command
            // per material), inside `gpuBounds`.
            bool gpu{false};
            vk::Buffer draws{};
            std::pair<glm::vec3, glm::vec3> gpuBounds{};
            // Droplets of spray may be in flight (spraySet is this frame's).
            bool spray{false};
        };

        // Shared by the particle passes, the filter, the composite and the
        // sprites (fluid_constants.glsl).
        struct LiquidConstants {
            glm::vec4 absorption{0.0f}; // rgb per metre, w opacity
            glm::vec4 albedo{0.0f};     // rgb (linear), w roughness
            glm::vec4 surface{0.0f};    // x index of refraction, y reflectance (F0), z scattering per metre, w drop radius (m)
            glm::vec4 screen{0.0f};     // x 1 / width, y 1 / height, z pixels per metre at 1 m, w small-drop pixels
            glm::vec4 motion{0.0f};     // x, y unused, z pass, w filter sigma (m)
            glm::vec4 narrow{0.0f};     // xy step (pixels), z depth range (m), w edge pull (m)
            glm::vec4 copied{0.0f, 0.0f, 1.0f, 1.0f};
        };
        static_assert(sizeof(LiquidConstants) == 112);
        struct ShadowConstants {
            glm::mat4 viewProj{1.0f};
            glm::vec4 towardLight{0.0f}; // xyz toward the light, w radius scale
        };
        static_assert(sizeof(ShadowConstants) == 80);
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
        // fluid_pool.frag's.
        struct PoolConstants {
            std::array<glm::vec4, 3> level{}; // origin x, z, cell size, cells per side
            glm::uvec4 first{0u};             // each level's first cell, w the material
            glm::vec4 params{0.0f};           // 1 / width, 1 / height, film depth, damp cells too
            glm::vec4 shape{0.0f};            // pool depth
        };
        static_assert(sizeof(PoolConstants) == 96);

        // Whether the slot holds this liquid's drops this frame.
        [[nodiscard]] static bool drawn(const Slot &slot, const FluidDraw &fluid);
        // One quad per drop of the liquid: its CPU range from `first`, or its
        // GPU run by indirect draw.
        static void drawDrops(vk::raii::CommandBuffer &commandBuffer, const Slot &slot, const FluidDraw &fluid,
                              uint32_t first);
        void createLayouts();
        void createPipelines();
        [[nodiscard]] vk::raii::Pipeline buildParticles(const char *vertex, const char *fragment, vk::Format color,
                                                        vk::Format depth, bool additive,
                                                        const vk::raii::PipelineLayout &layout, bool segments = false,
                                                        bool sheets = false) const;
        [[nodiscard]] vk::raii::Pipeline buildFullscreen(const char *fragment, vk::Format format,
                                                         const vk::raii::PipelineLayout &layout,
                                                         vk::Format depth = vk::Format::eUndefined,
                                                         bool keepDeepest = false) const;
        // What lies on surfaces, into the film image: `segments` the trails, else the stains.
        [[nodiscard]] vk::raii::Pipeline buildStain(bool segments = false) const;
        // Every liquid's threads and trails into the slot's buffer, once a frame.
        void uploadSegments(Slot &slot, const RenderFrame &frame) const;
        [[nodiscard]] Image createImage(vk::Extent2D extent, vk::Format format, vk::ImageUsageFlags usage,
                                        vk::ImageAspectFlags aspect) const;
        void rebuild(Slot &slot, vk::Extent2D extent);
        void reserve(Buffer &buffer, vk::DeviceSize bytes, vk::BufferUsageFlags usage) const;
        void writeSets(Slot &slot, vk::ImageView depthView, vk::ImageView skyMap, vk::Sampler skySampler);
        // The slot's images sized for `extent` and its sets written, once a frame.
        Slot &prepare(uint32_t slotIndex, vk::Extent2D extent, vk::ImageView depthView, vk::ImageView skyMap,
                      vk::Sampler skySampler);
        // The light the stain composite shades with: the sky's sun when
        // there is a sky, else the first directional light.
        static void sunlight(const RenderFrame &frame, glm::vec4 &sun, glm::vec4 &sunColor, glm::vec4 &ambient);

        Device &device_;
        const RenderPipeline &pipeline_;
        // The anisotropy pre-pass's kernels (shaders/compute/fluid_*.comp).
        std::unique_ptr<compute::Context> compute_;
        vk::raii::Sampler nearest_{nullptr};
        vk::raii::Sampler linear_{nullptr};
        vk::raii::DescriptorSetLayout singleLayout_{nullptr};
        vk::raii::DescriptorSetLayout particleLayout_{nullptr};
        vk::raii::DescriptorSetLayout compositeLayout_{nullptr};
        vk::raii::DescriptorSetLayout stainCompositeSetLayout_{nullptr};
        vk::raii::DescriptorSetLayout surfaceSetLayout_{nullptr};
        vk::raii::DescriptorPool pool_{nullptr};
        vk::raii::PipelineLayout stainLayout_{nullptr};
        vk::raii::PipelineLayout stainCompositeLayout_{nullptr};
        vk::raii::PipelineLayout poolLayout_{nullptr};
        vk::raii::PipelineLayout splatLayout_{nullptr};
        vk::raii::PipelineLayout fullscreenLayout_{nullptr};
        vk::raii::PipelineLayout compositePipelineLayout_{nullptr};
        vk::raii::PipelineLayout spriteLayout_{nullptr};
        vk::raii::PipelineLayout shadowLayout_{nullptr};
        vk::raii::Pipeline stainPipeline_{nullptr};
        vk::raii::Pipeline trailPipeline_{nullptr};
        vk::raii::Pipeline threadPipeline_{nullptr};
        vk::raii::Pipeline sheetPipeline_{nullptr};
        vk::raii::Pipeline stainCompositePipeline_{nullptr};
        vk::raii::Pipeline poolPipeline_{nullptr};
        vk::raii::Pipeline opaquePipeline_{nullptr};
        vk::raii::Pipeline depthPipeline_{nullptr};
        vk::raii::Pipeline thicknessPipeline_{nullptr};
        vk::raii::Pipeline filterPipeline_{nullptr};
        vk::raii::Pipeline compositePipeline_{nullptr};
        vk::raii::Pipeline spritePipeline_{nullptr};
        vk::raii::Pipeline sprayPipeline_{nullptr};
        vk::raii::Pipeline shadowPipeline_{nullptr};
        std::array<Slot, kSlots> slots_{};
        // Spray draws so far (the mist's per-frame dither offset).
        uint32_t sprayFrame_{0};
    };
}

#endif // YORK_FLUID_RENDERER_HXX
