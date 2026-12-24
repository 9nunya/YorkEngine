#ifndef YORK_WOUND_ATLASES_HXX
#define YORK_WOUND_ATLASES_HXX

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "render/device.hxx"
#include "render/render_frame.hxx"
#include "render/texture_image.hxx"
#include "render/vulkan_prelude.hxx"

namespace york::render {
    // Images laid on a MeshPart's surface (bruises, cuts, bullet holes): each
    // primitive that has any gets two maps in its uv0 space, painted from the
    // part's WoundLayer and repainted only when that changes. Nothing dries or
    // spreads here (that is StainAtlases, drawn over this). Painted on the
    // mesh's resting shape, so a wound keeps its place and form whatever the
    // pose it was dealt in. Per surface and primitive:
    //   filter  RGBA8 sRGB: the light the surface still returns; a the height
    //   flesh   RGBA8 sRGB: what covers it, premultiplied; a its gloss
    // both mipped, sampled by wounds.glsl through set 3.
    class WoundAtlases {
    public:
        using ShaderSource = std::function<vk::ShaderModule(std::string_view)>;

        static constexpr uint32_t kSlots = 3;
        // What one frame can paint; the rest waits for the next.
        static constexpr uint32_t kMaxMarksPerFrame = 2048;
        static constexpr uint32_t kMaxIndicesPerFrame = 3u << 18;
        // Not drawn for this long, an atlas is dropped (and painted again
        // from its layer if it comes back).
        static constexpr double kEvictSeconds = 10.0;

        struct Draw {
            std::shared_ptr<const WoundLayer> layer;
            vk::Buffer vertexBuffer{}; // the resting mesh
            glm::vec3 scale{1.0f};
        };

        [[nodiscard]] static std::span<const vk::DescriptorSetLayoutBinding> sampleBindings();

        explicit WoundAtlases(Device &device, const ShaderSource &shaders = {});
        ~WoundAtlases();
        WoundAtlases(const WoundAtlases &) = delete;
        WoundAtlases &operator=(const WoundAtlases &) = delete;

        void record(vk::CommandBuffer commands, uint32_t slot, std::span<const Draw> draws, double now);

        [[nodiscard]] vk::DescriptorSet sampleSet(uint64_t surface, uint32_t primitive) const;
        [[nodiscard]] vk::DescriptorSet defaultSampleSet() const noexcept { return defaultSet_; }
        [[nodiscard]] std::size_t atlasCount() const noexcept { return atlases_.size(); }
        // Level 0 of an atlas's maps, in SHADER_READ_ONLY_OPTIMAL (tests).
        [[nodiscard]] std::pair<vk::Image, vk::Image> images(uint64_t surface, uint32_t primitive) const;

    private:
        struct Image {
            vk::raii::DeviceMemory memory{nullptr};
            vk::raii::Image image{nullptr};
            vk::raii::ImageView view{nullptr};   // every level
            vk::raii::ImageView target{nullptr}; // level 0
        };
        struct Atlas {
            uint32_t resolution{};
            uint32_t levels{};
            uint64_t revision{};
            std::array<Image, 2> maps;
            vk::raii::DescriptorPool pool{nullptr};
            vk::DescriptorSet set{};
            double lastSeen{};
        };
        struct Sheet {
            std::shared_ptr<const WoundSheet> source;
            std::unique_ptr<TextureImage> filter, flesh;
            vk::raii::DescriptorPool pool{nullptr};
            std::array<vk::DescriptorSet, kSlots> sets{};
        };
        struct Retired {
            std::unique_ptr<Atlas> atlas;
            uint64_t until{};
        };
        struct Slot {
            vk::raii::DeviceMemory markMemory{nullptr}, indexMemory{nullptr};
            vk::raii::Buffer marks{nullptr}, indices{nullptr};
            void *mappedMarks{}, *mappedIndices{};
        };

        [[nodiscard]] Image makeImage(uint32_t size, uint32_t levels) const;
        [[nodiscard]] std::unique_ptr<Atlas> makeAtlas(uint32_t resolution) const;
        const Sheet &sheet(const std::shared_ptr<const WoundSheet> &source);
        void paint(vk::CommandBuffer commands, Atlas &atlas, const Draw &draw, vk::DescriptorSet inputs, vk::Buffer indices,
                   uint32_t firstMark, uint32_t markCount, uint32_t firstIndex, uint32_t indexCount) const;
        void writeSampleSet(vk::DescriptorSet set, const std::array<Image, 2> &maps) const;
        [[nodiscard]] const vk::raii::detail::DeviceDispatcher &dispatcher() const {
            return *device_.getDevice().getDispatcher();
        }

        Device &device_;
        vk::raii::Sampler sampler_{nullptr};
        vk::raii::DescriptorSetLayout sampleLayout_{nullptr}, inputLayout_{nullptr};
        vk::raii::PipelineLayout layout_{nullptr};
        vk::raii::Pipeline pipeline_{nullptr};
        std::array<Slot, kSlots> slots_;
        vk::raii::DescriptorPool defaultPool_{nullptr};
        std::array<Image, 2> defaults_;
        vk::DescriptorSet defaultSet_{};
        bool defaultsCleared_{false};
        std::map<std::pair<uint64_t, uint32_t>, std::unique_ptr<Atlas>> atlases_;
        std::unordered_map<const WoundSheet *, std::unique_ptr<Sheet>> sheets_;
        std::vector<Retired> retired_;
        uint64_t recordCount_{0};
    };
}

#endif // YORK_WOUND_ATLASES_HXX
