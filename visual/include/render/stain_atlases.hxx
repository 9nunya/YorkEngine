#ifndef YORK_STAIN_ATLASES_HXX
#define YORK_STAIN_ATLASES_HXX

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <glm/glm.hpp>

#include "render/device.hxx"
#include "render/render_frame.hxx"
#include "render/vulkan_prelude.hxx"
#include "types/mesh_data.hxx"

namespace york::render {
    // Per-part stain atlases in uv0 space: what has landed on a MeshPart
    // (blood, mud, water) is painted into textures of its own, so it shows on
    // whatever part it hit (skin, garments, props) and follows the surface as
    // it moves and deforms. Per surface (RenderItem::stainSurface):
    //   colour  RGBA8: rgb the deposit's linear albedo premultiplied by a, its
    //           coverage (ping-pong pair)
    //   wet     R8 (RGBA8 where R8 storage images are missing): wetness
    //           (ping-pong pair)
    //   mask    R8: 1 on texels inside a uv0 chart
    // Each frame, outside any rendering, record() creates the atlases first
    // seen, rasterizes their chart masks, lays the frame's impacts (the mesh
    // drawn in uv0 space, each texel taking the impacts near its surface
    // point), and runs the update (drying, wicking, seam dilation) on atlases
    // that are due, a few times a second each, staggered. Afterwards every
    // atlas is ready to be sampled by a fragment shader (set 2, sampleSet()).
    // Needs only a Device: tests run it headless.
    class StainAtlases {
    public:
        // A compiled engine shader module by file name ("stain/uv.vert").
        using ShaderSource = std::function<vk::ShaderModule(std::string_view)>;

        // Impact buffers, one per frame slot plus one.
        static constexpr uint32_t kSlots = 3;
        // Impacts one draw passes to the splat; more are drawn in more passes.
        static constexpr uint32_t kMaxImpactsPerDraw = 64;
        // Impacts one frame can lay over every atlas; the rest are dropped.
        static constexpr uint32_t kMaxImpactsPerFrame = 2048;
        // An atlas not drawn for this long is evicted (its stains are lost).
        static constexpr double kEvictSeconds = 10.0;
        // Seconds between two updates of one atlas.
        static constexpr double kUpdateInterval = 0.1;

        // One part's atlas work this frame.
        struct Draw {
            uint64_t surface{};
            uint32_t resolution{};
            float absorbency{};
            bool clear{false};
            std::span<const StainImpact> impacts;
            // The mesh as drawn this frame (the deformed copy for a skinned
            // part); a null vertex buffer only keeps an existing atlas alive
            // (a hidden part). The chart mask is redrawn when meshKey changes.
            uint64_t meshKey{};
            vk::Buffer vertexBuffer{};
            vk::DeviceSize vertexOffset{0};
            vk::Buffer indexBuffer{};
            std::span<const types::MeshPrimitiveData> primitives;
            // Metres per model unit along each axis (the part's Size), so
            // impact radii and the stain's noise are in metres.
            glm::vec3 scale{1.0f};
        };

        // The set 2 contract the lit fragment shader reads (stain.glsl):
        // binding 0 the colour atlas, binding 1 the wetness, both sampled.
        [[nodiscard]] static std::span<const vk::DescriptorSetLayoutBinding> sampleBindings();

        // With no `shaders`, compiles the GLSL from the source tree
        // (development builds and tests).
        explicit StainAtlases(Device &device, const ShaderSource &shaders = {});
        ~StainAtlases();
        StainAtlases(const StainAtlases &) = delete;
        StainAtlases &operator=(const StainAtlases &) = delete;

        // `slot` picks the impact buffer (a frame slot whose previous use has
        // finished on the GPU); `now` is seconds on any steady clock.
        void record(vk::CommandBuffer commands, uint32_t slot, std::span<const Draw> draws, double now);

        // The set to bind at set 2 for `surface`: its atlas, or 1x1 zero
        // maps when it has none.
        [[nodiscard]] vk::DescriptorSet sampleSet(uint64_t surface) const;
        [[nodiscard]] vk::DescriptorSet defaultSampleSet() const noexcept { return defaultSet_; }
        [[nodiscard]] vk::DescriptorSetLayout sampleLayout() const noexcept { return *sampleLayout_; }

        // An atlas's current images, all in SHADER_READ_ONLY_OPTIMAL after
        // record() (for tests and tools reading it back).
        struct AtlasImages {
            vk::Image color{};
            vk::Image wet{};
            vk::Image mask{};
            vk::Format wetFormat{};
            uint32_t resolution{};
        };
        [[nodiscard]] std::optional<AtlasImages> images(uint64_t surface) const;
        [[nodiscard]] std::size_t atlasCount() const noexcept { return atlases_.size(); }
        [[nodiscard]] vk::Format wetFormat() const noexcept { return wetFormat_; }

    private:
        struct Image {
            vk::raii::DeviceMemory memory{nullptr};
            vk::raii::Image image{nullptr};
            vk::raii::ImageView view{nullptr};
            vk::ImageLayout layout{vk::ImageLayout::eUndefined};
            vk::PipelineStageFlags stage{vk::PipelineStageFlagBits::eTopOfPipe};
            vk::AccessFlags access{};
        };
        struct Atlas {
            uint32_t resolution{};
            float absorbency{};
            uint64_t meshKey{};
            bool masked{false};
            std::array<Image, 2> color;
            std::array<Image, 2> wet;
            Image mask;
            uint32_t current{0};
            vk::raii::DescriptorPool pool{nullptr};
            // sample[k] reads color/wet[k]; update[k] reads k and writes 1 - k.
            std::array<vk::DescriptorSet, 2> sample{};
            std::array<vk::DescriptorSet, 2> update{};
            double lastSeen{};
            double lastUpdate{};
            double nextUpdate{};
            // Upper bound on the wettest UNORM8 texel. One last update
            // copies the final dry colours into the chart gutter.
            int wetBound{};
            // The slowest dry rate (wetness per second) laid on it.
            float slowestRate{0.1f};
            bool gutterDirty{};
        };
        struct Retired {
            std::unique_ptr<Atlas> atlas;
            uint64_t until{};
        };

        [[nodiscard]] Image makeImage(uint32_t size, vk::Format format, vk::ImageUsageFlags usage) const;
        [[nodiscard]] std::unique_ptr<Atlas> makeAtlas(uint64_t surface, uint32_t resolution, double now) const;
        void transition(vk::CommandBuffer commands, Image &image, vk::ImageLayout layout, vk::PipelineStageFlags stage,
                        vk::AccessFlags access, bool discard = false) const;
        void clearImage(vk::CommandBuffer commands, Image &image) const;
        void drawMask(vk::CommandBuffer commands, Atlas &atlas, const Draw &draw) const;
        void drawSplat(vk::CommandBuffer commands, Atlas &atlas, const Draw &draw, uint32_t slot, uint32_t first,
                       uint32_t count) const;
        void update(vk::CommandBuffer commands, Atlas &atlas, double now) const;
        [[nodiscard]] const vk::raii::detail::DeviceDispatcher &dispatcher() const {
            return *device_.getDevice().getDispatcher();
        }

        Device &device_;
        vk::Format wetFormat_{vk::Format::eR8Unorm};
        vk::raii::Sampler linearSampler_{nullptr};
        vk::raii::Sampler nearestSampler_{nullptr};
        vk::raii::DescriptorSetLayout sampleLayout_{nullptr};
        vk::raii::DescriptorSetLayout impactLayout_{nullptr};
        vk::raii::DescriptorSetLayout updateSetLayout_{nullptr};
        vk::raii::PipelineLayout drawLayout_{nullptr};
        vk::raii::PipelineLayout updatePipelineLayout_{nullptr};
        vk::raii::Pipeline maskPipeline_{nullptr};
        vk::raii::Pipeline splatPipeline_{nullptr};
        vk::raii::Pipeline updatePipeline_{nullptr};

        // Impacts for the splat, one host-visible buffer per slot.
        struct ImpactSlot {
            vk::raii::DeviceMemory memory{nullptr};
            vk::raii::Buffer buffer{nullptr};
            void *mapped{};
            vk::DescriptorSet set{};
        };
        std::array<ImpactSlot, kSlots> impactSlots_;
        vk::raii::DescriptorPool sharedPool_{nullptr};

        // What a part without an atlas samples: 1x1, all zero.
        Image defaultColor_;
        Image defaultWet_;
        vk::DescriptorSet defaultSet_{};
        bool defaultsCleared_{false};

        std::unordered_map<uint64_t, std::unique_ptr<Atlas>> atlases_;
        std::vector<Retired> retired_;
        uint64_t recordCount_{0};
    };
}

#endif // YORK_STAIN_ATLASES_HXX
