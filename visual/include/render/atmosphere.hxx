#ifndef YORK_RENDER_ATMOSPHERE_HXX
#define YORK_RENDER_ATMOSPHERE_HXX

#include <array>
#include <cstdint>

#include <glm/glm.hpp>

#include "render/device.hxx"
#include "render/render_frame.hxx"
#include "render/render_pipeline.hxx"

namespace york::render {
    // Sky, clouds and volumetric fog for the scene pass. Each frame:
    //
    //   before the scene  the sky map (the air's radiance in every
    //                     direction, mip-blurred for image lighting) and
    //                     the half-resolution clouds;
    //   in the scene pass the sky behind everything (sun, moon, stars,
    //                     clouds), drawn where depth is still clear;
    //   after opaque      half-resolution height fog with shadowed light
    //                     shafts, marched against the scene depth, then
    //                     blended over the scene.
    //
    // The sky map is set 0 binding 2 of the frame set, so lit materials
    // sample it too; it is valid (black) while no sky has been drawn.
    class Atmosphere {
    public:
        static constexpr uint32_t kSlots = 2;
        static constexpr uint32_t kSkyMapWidth = 256;
        static constexpr uint32_t kSkyMapHeight = 128;

        Atmosphere(Device &device, const RenderPipeline &pipeline);
        ~Atmosphere();

        Atmosphere(const Atmosphere &) = delete;
        Atmosphere &operator=(const Atmosphere &) = delete;

        [[nodiscard]] vk::ImageView skyMapView() const { return *skyMapView_; }
        [[nodiscard]] vk::Sampler skyMapSampler() const { return *skyMapSampler_; }

        // Once per frame, before prepare: this frame's world->clip matrix.
        // Atmosphere keeps the previous one to reproject the temporal cloud
        // and fog history, and drops the history on a camera cut (a large
        // rotation) so nothing smears across the jump.
        void setViewProjection(const glm::mat4 &viewProjection);
        // The fog is marched at 1 / `divisor` of the scene's resolution (2 or 4).
        void setFogDivisor(uint32_t divisor) { fogDivisor_ = divisor; }

        // After the slot's fence: size its layers for `extent` (clouds at
        // quarter, fog at half resolution) and point it at this frame's depth.
        void prepare(uint32_t slot, vk::Extent2D extent, vk::ImageView depthView);
        // The depth buffer was remade: rewrite the slot sets next prepare.
        // The next frame's camera has nothing to do with the last one's (a
        // script screenshot): retrace it from nothing.
        void invalidateHistory() noexcept { haveHistory_ = false; }
        void invalidateDepth() { for (Slot &slot : slots_) slot.depthView = vk::ImageView{}; }

        // Outside any rendering: the sky map and its mips, and the clouds.
        void recordBeforeScene(vk::raii::CommandBuffer &commandBuffer, uint32_t slot,
                               vk::DescriptorSet frameSet, const SkySettings &sky);
        // Inside the scene pass (HDR colour + depth), after opaque geometry.
        void recordSky(vk::raii::CommandBuffer &commandBuffer, uint32_t slot,
                       vk::DescriptorSet frameSet, vk::Extent2D extent) const;
        // Outside rendering, with the depth in DEPTH_STENCIL_READ_ONLY_OPTIMAL.
        void recordFog(vk::raii::CommandBuffer &commandBuffer, uint32_t slot,
                       vk::DescriptorSet frameSet, const SkySettings &sky);
        // Inside the post-opaque pass (HDR colour + read-only depth).
        void recordFogApply(vk::raii::CommandBuffer &commandBuffer, uint32_t slot,
                            vk::DescriptorSet frameSet, vk::Extent2D extent, const SkySettings &sky) const;

        // The fog pass also lays the air's own haze (aerial perspective)
        // over distant geometry, so it runs whenever there is a sky.
        [[nodiscard]] static bool fogEnabled(const SkySettings &sky) noexcept {
            return sky.enabled;
        }

    private:
        struct Image {
            vk::raii::DeviceMemory memory{nullptr};
            vk::raii::Image image{nullptr};
            vk::raii::ImageView view{nullptr};
            vk::Extent2D extent{};
        };
        struct Slot {
            vk::Extent2D extent{};
            Image clouds;
            Image fog;
            vk::ImageView depthView{};
            vk::raii::DescriptorSet set{nullptr};
            // This frame the layer must fully retrace (no usable history):
            // the first frame, a resize, a camera cut, or the other slot
            // not having drawn it last frame.
            bool resetClouds{true};
            bool resetFog{true};
            // Drawn by the slot's last frame, so readable as history.
            bool cloudsDrawn{false};
            bool fogDrawn{false};
        };

        void createSkyMap();
        void createNoise();
        void createEmptyLayer();
        void primeLayer(Image &image) const;
        void createPipelines();
        [[nodiscard]] vk::raii::Pipeline buildPipeline(const char *fragment, bool scene, bool depthTest,
                                                       bool fogBlend) const;
        [[nodiscard]] Image createImage2D(vk::Extent2D extent) const;
        void rebuildSlot(Slot &slot, vk::Extent2D extent);
        void writeSlotSet(Slot &slot, const Image &historyClouds, const Image &historyFog) const;
        void uploadVolume(Image &target, uint32_t size, const std::vector<uint8_t> &rgba) const;
        void bindSets(vk::raii::CommandBuffer &commandBuffer, vk::DescriptorSet frameSet, const Slot &slot) const;

        Device &device_;
        const RenderPipeline &pipeline_;

        vk::raii::Sampler linearClamp_{nullptr};
        vk::raii::Sampler linearRepeat_{nullptr};
        vk::raii::Sampler depthSampler_{nullptr};
        vk::raii::Sampler skyMapSampler_{nullptr};

        vk::raii::DeviceMemory skyMapMemory_{nullptr};
        vk::raii::Image skyMap_{nullptr};
        vk::raii::ImageView skyMapView_{nullptr};
        vk::raii::ImageView skyMapTargetView_{nullptr};
        uint32_t skyMapMips_{};
        bool skyMapValid_{false};

        Image shapeNoise_;
        Image detailNoise_;
        // A 1x1 black layer, valid and shader-readable, bound as the history
        // of a slot whose partner is not yet usable (first frame / mid-resize).
        Image emptyLayer_;

        vk::raii::DescriptorSetLayout setLayout_{nullptr};
        vk::raii::DescriptorPool pool_{nullptr};
        vk::raii::PipelineLayout layout_{nullptr};
        vk::raii::Pipeline skyMapPipeline_{nullptr};
        vk::raii::Pipeline cloudsPipeline_{nullptr};
        vk::raii::Pipeline skyPipeline_{nullptr};
        vk::raii::Pipeline fogPipeline_{nullptr};
        vk::raii::Pipeline fogApplyPipeline_{nullptr};
        std::array<Slot, kSlots> slots_;
        float frameCounter_{};

        uint32_t fogDivisor_{2};
        // Temporal reprojection state (set by setViewProjection each frame).
        glm::mat4 reprojViewProj_{1.0f};  // last frame's world->clip, pushed to the shaders.
        glm::mat4 prevViewProj_{1.0f};    // kept to become next frame's reproj matrix.
        bool haveHistory_{false};
        // The slot this frame draws; the other one is its history.
        uint32_t activeSlot_{0};
        bool cameraCut_{true};            // force a full retrace next frame.

        // Sky map amortisation: the map is only re-rendered when the sun,
        // moon or atmosphere parameters move materially, since lit materials
        // keep sampling last frame's otherwise.
        struct SkyMapSignature {
            glm::vec3 sunDirection{0.0f};
            float sunIlluminance{-1.0f};
            glm::vec3 moonDirection{0.0f};
            float moonIlluminance{-1.0f};
            float rayleigh{-1.0f};
            float mie{-1.0f};
            float mieAnisotropy{-2.0f};
            glm::vec3 groundAlbedo{-1.0f};
            float ambientIntensity{-1.0f};
        };
        SkyMapSignature skyMapSignature_{};
        bool skyMapSignatureValid_{false};
    };
}

#endif // YORK_RENDER_ATMOSPHERE_HXX
