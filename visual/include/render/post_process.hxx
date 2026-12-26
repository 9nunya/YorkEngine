#ifndef YORK_POST_PROCESS_HXX
#define YORK_POST_PROCESS_HXX

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <vector>

#include <glm/glm.hpp>

#include "render/device.hxx"
#include "render/render_frame.hxx"
#include "render/render_pipeline.hxx"

namespace york::render {
    // Owns the HDR scene image of each frame slot and turns it into the
    // output image: bloom (COD:AW downsample/tent upsample chain), exposure
    // (manual, or adapted to the scene's geometric-mean luminance read back
    // from the GPU), and ACES tonemapping.
    class PostProcess {
    public:
        static constexpr uint32_t kSlots = 2;
        static constexpr uint32_t kMaxBloomLevels = 6;
        // The auto-exposure luminance image is this size, averaged by blits.
        static constexpr uint32_t kLuminanceSize = 128;

        PostProcess(Device &device, const RenderPipeline &pipeline);
        ~PostProcess();

        PostProcess(const PostProcess &) = delete;
        PostProcess &operator=(const PostProcess &) = delete;

        // Sizes slot `slot` for `extent`. Only after the slot's fence: it
        // may destroy images the slot's last submission used. Also reads
        // the luminance that submission measured.
        // `outputExtent` is the final image the anti-aliasing resolve works at.
        void prepare(uint32_t slot, vk::Extent2D extent, const PostProcessSettings &settings, vk::ImageView depthView,
                     vk::Image depthImage, vk::Extent2D outputExtent);
        // The opaque scene pass's second target: its ambient light.
        [[nodiscard]] vk::Image ambientImage(uint32_t slot) const { return *slots_[slot].ambient.image; }
        [[nodiscard]] vk::ImageView ambientView(uint32_t slot) const { return *slots_[slot].ambient.view; }
        // Its third: the surface (normal, roughness, reflectance) for
        // screen-space reflections.
        [[nodiscard]] vk::Image surfaceImage(uint32_t slot) const { return *slots_[slot].surface.image; }
        [[nodiscard]] vk::ImageView surfaceView(uint32_t slot) const { return *slots_[slot].surface.view; }
        // Screen motion of the parts that move by themselves, for motion blur
        // and the temporal resolve. The renderer draws it every frame either
        // is on, and leaves it SHADER_READ_ONLY.
        [[nodiscard]] vk::Image velocityImage(uint32_t slot) const { return *slots_[slot].velocity.image; }
        [[nodiscard]] vk::ImageView velocityView(uint32_t slot) const { return *slots_[slot].velocity.view; }
        // Whether anything was drawn into it this frame: motion blur then
        // runs even under a camera that stands still.
        void setPartsMoved(const bool moved) noexcept { partsMoved_ = moved; }
        // After ambient occlusion, before the fog: what is on screen is
        // reflected in smooth and wet surfaces, replacing the share of sky
        // light they already took (the sky map is the fallback where a ray
        // leaves the screen). The scene and surface images are colour
        // attachments; the depth is read-only. Leaves the scene an attachment.
        void recordReflections(vk::raii::CommandBuffer &commandBuffer, uint32_t slot, const RenderFrame &frame,
                               vk::ImageView skyMap, vk::Sampler skySampler);
        // Between the opaque pass and the fog: takes the occluded ambient
        // light away. The scene and ambient images are still attachments;
        // the depth is DEPTH_STENCIL_READ_ONLY_OPTIMAL.
        void recordAmbientOcclusion(vk::raii::CommandBuffer &commandBuffer, uint32_t slot, const RenderFrame &frame);
        // The depth buffer was remade (maybe at the same handle value):
        // every slot rewrites its sets next prepare.
        void invalidateDepth() { for (Slot &slot : slots_) slot.depthView = vk::ImageView{}; }
        // Drops the anti-aliasing history so the next frame resolves on its
        // own: a frame from an unrelated camera (a script screenshot) must not
        // blend with the last view.
        void invalidateHistory() noexcept {
            historyValid_ = false;
            aaPreviousViewProjection_.reset();
        }

        // The scene renders here (COLOR_ATTACHMENT_OPTIMAL during the pass).
        [[nodiscard]] vk::Image sceneImage(uint32_t slot) const { return *slots_[slot].scene.image; }
        [[nodiscard]] vk::ImageView sceneView(uint32_t slot) const { return *slots_[slot].scene.view; }

        // After the scene pass: sun rays, depth of field and motion blur,
        // then bloom, luminance, and exposure + tonemap into `output`, which
        // ends in COLOR_ATTACHMENT_OPTIMAL. The scene image must be in
        // COLOR_ATTACHMENT_OPTIMAL with its writes not yet waited on, the
        // depth in DEPTH_STENCIL_READ_ONLY_OPTIMAL.
        void record(vk::raii::CommandBuffer &commandBuffer, uint32_t slot, vk::Image output,
                    vk::ImageView outputView, vk::Extent2D extent, const RenderFrame &frame);

        // The exposure multiplier the last recorded frame used.
        [[nodiscard]] float exposure() const noexcept { return exposure_; }

    private:
        struct Image {
            vk::raii::DeviceMemory memory{nullptr};
            vk::raii::Image image{nullptr};
            vk::raii::ImageView view{nullptr};
            // One view per mip level, for render targets (luminance chain).
            vk::Extent2D extent{};
        };
        struct Slot {
            vk::Extent2D extent{};
            Image scene;
            std::vector<Image> bloom;
            Image luminance;
            uint32_t luminanceMips{};
            vk::raii::DeviceMemory readbackMemory{nullptr};
            vk::raii::Buffer readbackBuffer{nullptr};
            void *readbackMapped{};
            // The readback buffer holds a value this slot's last frame wrote.
            bool readbackPending{false};
            vk::raii::DescriptorSet tonemapSet{nullptr};
            vk::raii::DescriptorSet luminanceSet{nullptr};
            // downSets[i] samples level i's source (the scene for level 0).
            std::vector<vk::raii::DescriptorSet> downSets;
            // upSets[i] samples level i + 1, drawn onto level i.
            std::vector<vk::raii::DescriptorSet> upSets;
            // Cinematic passes: a full-res HDR copy and two half-res images.
            Image work;
            Image halfA;
            Image halfB;
            // Sun rays mask and radial blur run at quarter resolution: the
            // shafts are low frequency, so a quarter-res mask+blur reads a
            // quarter of the texels of the 48-tap gather and is upsampled
            // bilinearly by the additive apply onto the full-res scene.
            Image raysA;
            Image raysB;
            Image ambient;
            Image surface;
            Image velocity;
            vk::raii::DescriptorSet reflectionSet{nullptr};
            vk::raii::DescriptorSet reflectionApplySet{nullptr};
            Image occlusion;
            vk::ImageView depthView{};
            vk::Image depthImage{};
            vk::raii::DescriptorSet gtaoSet{nullptr};
            vk::raii::DescriptorSet aoApplySet{nullptr};
            // Autofocus: the depths around the screen centre, read back.
            vk::raii::DeviceMemory focusMemory{nullptr};
            vk::raii::Buffer focusBuffer{nullptr};
            void *focusMapped{};
            bool focusPending{false};
            glm::vec2 focusLens{0.0f};
            vk::raii::DescriptorSet raysMaskSet{nullptr};
            vk::raii::DescriptorSet raysBlurSet{nullptr};
            vk::raii::DescriptorSet raysApplySet{nullptr};
            vk::raii::DescriptorSet cocSet{nullptr};
            vk::raii::DescriptorSet bokehSet{nullptr};
            vk::raii::DescriptorSet dofApplySet{nullptr};
            vk::raii::DescriptorSet motionSet{nullptr};
            Image motionTiles;   // the fastest motion around each 24x24 block
            // Anti-aliasing: the tonemapped frame at output size, and the
            // resolve's sets, one per history parity (it reads the other
            // history image and writes its own).
            Image ldr;
            std::array<vk::raii::DescriptorSet, 2> aaSet{vk::raii::DescriptorSet{nullptr}, vk::raii::DescriptorSet{nullptr}};
        };
        // Push constants of the cinematic passes (cinematic.glsl).
        struct CinematicConstants {
            glm::mat4 reprojection{1.0f};
            glm::vec4 sun{0.0f};
            glm::vec4 lens{0.0f};
            glm::vec4 amounts{0.0f};
            glm::vec4 extra{0.0f};
        };

        // Push constants of tonemap.frag.
        struct TonemapConstants {
            glm::vec4 params{0.0f}; // exposure, bloom mix, encode sRGB, grain
            glm::vec4 film{0.0f};   // strength, contrast, saturation, warmth
            glm::vec4 film2{0.0f};  // x frame counter
        };
        [[nodiscard]] TonemapConstants tonemapConstants(const PostProcessSettings &settings, float bloomMix,
                                                        bool finalPicture, bool encoded = false) const;

        // Push constants of ssr.frag and ssr_apply.frag.
        struct ReflectionConstants {
            glm::vec4 projection{0.0f};   // P[0][0], P[1][1], P[2][2], P[3][2]
            glm::vec4 viewToWorld0{0.0f}; // columns of the camera rotation
            glm::vec4 viewToWorld1{0.0f};
            glm::vec4 viewToWorld2{0.0f};
            glm::vec4 params{0.0f};       // xy 1 / size, z frame, w sky light intensity
            glm::vec4 params2{0.0f};      // x strength, y max ray length (m)
        };
        static_assert(sizeof(ReflectionConstants) == 96);

        void createPipelines();
        // Builds the anti-aliasing images for `outputExtent` (idling the GPU
        // when they change size: both slots share the history).
        void prepareAntiAliasing(vk::Extent2D sceneExtent, vk::Extent2D outputExtent, bool temporal);
        void writeAaSets(Slot &slot);
        void recordAntiAliasing(vk::raii::CommandBuffer &commandBuffer, Slot &slot, vk::Image output,
                                vk::ImageView outputView, vk::Extent2D extent, const RenderFrame &frame,
                                float bloomMix);
        [[nodiscard]] vk::raii::Pipeline buildPipeline(const char *fragment, vk::Format format,
                                                       const vk::raii::PipelineLayout &layout, bool additive,
                                                       bool subtract = false, bool mixed = false) const;
        void readFocus(Slot &slot);
        [[nodiscard]] Image createImage(vk::Extent2D extent, vk::Format format, vk::ImageUsageFlags usage,
                                        uint32_t mips = 1) const;
        void rebuildSlot(Slot &slot, vk::Extent2D extent);
        [[nodiscard]] vk::raii::DescriptorSet singleImageSet(vk::ImageView view) const;
        void readLuminance(Slot &slot, const PostProcessSettings &settings);
        void writeCinematicSets(Slot &slot);
        [[nodiscard]] vk::raii::DescriptorSet cinematicSet(vk::ImageView primary, vk::ImageView depth,
                                                           vk::ImageView secondary, vk::ImageView velocity = {}) const;
        void recordCinematic(vk::raii::CommandBuffer &commandBuffer, Slot &slot, const RenderFrame &frame);
        void cinematicPass(vk::raii::CommandBuffer &commandBuffer, const vk::raii::Pipeline &pipeline,
                           const vk::raii::DescriptorSet &set, const Image &target, vk::AttachmentLoadOp load,
                           const CinematicConstants &constants);

        Device &device_;
        const RenderPipeline &pipeline_;
        vk::Format outputFormat_{};
        bool canMeasureLuminance_{false};

        vk::raii::Sampler sampler_{nullptr};
        vk::raii::DescriptorSetLayout singleLayout_{nullptr};
        vk::raii::DescriptorSetLayout tonemapLayout_{nullptr};
        vk::raii::DescriptorPool pool_{nullptr};
        vk::raii::PipelineLayout singlePipelineLayout_{nullptr};
        vk::raii::PipelineLayout tonemapPipelineLayout_{nullptr};
        vk::raii::Pipeline downPipeline_{nullptr};
        vk::raii::Pipeline upPipeline_{nullptr};
        vk::raii::Pipeline luminancePipeline_{nullptr};
        vk::raii::Pipeline tonemapPipeline_{nullptr};
        // Anti-aliasing: tonemap to an unencoded HDR-format image, resolve
        // (FXAA or TAA) into the history, present (sharpen + encode) to the output.
        vk::raii::Pipeline tonemapLdrPipeline_{nullptr};
        vk::raii::Pipeline aaPipeline_{nullptr};
        // FXAA has no history: 8-bit tonemapped picture, then edges, stretch
        // and encoding in one pass onto the output.
        vk::raii::Pipeline tonemapFxaaPipeline_{nullptr};
        vk::raii::Pipeline fxaaPipeline_{nullptr};
        bool aaTemporal_{true};   // what the images below were made for
        vk::raii::Pipeline presentPipeline_{nullptr};
        std::array<Image, 2> history_;
        std::array<vk::raii::DescriptorSet, 2> presentSet_{vk::raii::DescriptorSet{nullptr}, vk::raii::DescriptorSet{nullptr}};
        // history_[i] has been written (so it is in SHADER_READ_ONLY).
        std::array<bool, 2> historyPrimed_{false, false};
        vk::Extent2D historyExtent_{};
        uint32_t historyIndex_{0};
        // The previous frame's resolve is a usable history.
        bool historyValid_{false};
        std::optional<glm::mat4> aaPreviousViewProjection_;
        vk::raii::Sampler depthSampler_{nullptr};
        vk::raii::DescriptorSetLayout cinematicLayout_{nullptr};
        vk::raii::DescriptorPool cinematicPool_{nullptr};
        vk::raii::PipelineLayout cinematicPipelineLayout_{nullptr};
        vk::raii::Pipeline raysMaskPipeline_{nullptr};
        vk::raii::Pipeline raysBlurPipeline_{nullptr};
        vk::raii::Pipeline raysApplyPipeline_{nullptr};
        vk::raii::Pipeline cocPipeline_{nullptr};
        vk::raii::Pipeline bokehPipeline_{nullptr};
        vk::raii::Pipeline dofApplyPipeline_{nullptr};
        vk::raii::Pipeline motionPipeline_{nullptr};
        vk::raii::Pipeline motionTilesPipeline_{nullptr};
        vk::raii::Pipeline gtaoPipeline_{nullptr};
        vk::raii::Pipeline aoApplyPipeline_{nullptr};
        // Screen-space reflections: the scene (or, to apply them, what the
        // half resolution pass found), depth, surface, sky map.
        vk::raii::DescriptorSetLayout reflectionLayout_{nullptr};
        vk::raii::DescriptorPool reflectionPool_{nullptr};
        vk::raii::PipelineLayout reflectionPipelineLayout_{nullptr};
        vk::raii::Pipeline reflectionPipeline_{nullptr};
        vk::raii::Pipeline reflectionApplyPipeline_{nullptr};
        float reflectionFrame_{0.0f};
        float filmFrame_{0.0f};
        bool partsMoved_{false};
        // Autofocus distance (m), eased toward what the centre shows.
        float focus_{10.0f};
        std::chrono::steady_clock::time_point lastFocus_{};
        bool canReadDepth_{false};
        // Last frame's view-projection, for motion blur.
        std::optional<glm::mat4> previousViewProjection_;
        std::array<Slot, kSlots> slots_;

        // Auto exposure: log2 of the adapted scene luminance, smoothed on
        // the CPU from readbacks two frames old.
        std::optional<float> adaptedLog2Luminance_;
        std::chrono::steady_clock::time_point lastAdaptation_{};
        float exposure_{1.0f};
    };
}

#endif // YORK_POST_PROCESS_HXX
