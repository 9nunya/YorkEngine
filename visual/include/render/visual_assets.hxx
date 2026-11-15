#ifndef YORK_VISUAL_ASSETS_HXX
#define YORK_VISUAL_ASSETS_HXX

#include <cstdint>
#include <cstddef>
#include <map>
#include <memory>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include "render/texture_image.hxx"
#include "render/resource_id.hxx"
#include "types/mesh.hxx"
#include "types/fragment_material_params.hxx"
#include "types/scene_data.hxx"
#include "types/texture_data.hxx"

namespace york::render {
    class Device;
    class RenderPipeline;

    struct SceneAssetHandles {
        std::vector<MeshId> meshes;
        std::vector<MaterialId> materials;
    };

    // Owns uploaded visual resources. It contains no scene graph, object
    // transforms, camera selection, or gameplay state.
    class VisualAssets {
    public:
        VisualAssets(Device &device, const RenderPipeline &pipeline);
        ~VisualAssets();
        VisualAssets(const VisualAssets &) = delete;
        VisualAssets &operator=(const VisualAssets &) = delete;

        void initialize();
        [[nodiscard]] SceneAssetHandles loadSceneData(const types::VisualAssetBundle &data);
        void clear();

        [[nodiscard]] const types::Mesh &mesh(MeshId id) const;
        [[nodiscard]] const types::SceneMaterialData &material(MaterialId id) const;
        [[nodiscard]] const vk::DescriptorSet &materialDescriptorSet(MaterialId id) const;
        [[nodiscard]] const vk::DescriptorSet &fallbackDescriptorSet() const
            { return *fallbackDescriptorSet_; }

    private:
        struct MaterialResource {
            types::SceneMaterialData data;
            vk::raii::DeviceMemory parameterMemory{nullptr};
            vk::raii::Buffer parameterBuffer{nullptr};
            vk::raii::DescriptorSet descriptorSet{nullptr};
        };

        void createFallbackResources();
        [[nodiscard]] vk::raii::Sampler createSampler(const types::SamplerData &data) const;
        [[nodiscard]] types::FragmentMaterialParams makeMaterialParams(
            const types::SceneMaterialData &data) const;
        [[nodiscard]] size_t createTextureVariant(
            const types::VisualAssetBundle &data,
            uint32_t imageIndex,
            types::TextureColorSpace colorSpace,
            bool normalMap,
            std::map<std::tuple<uint32_t, types::TextureColorSpace, bool>, size_t> &cache);

        Device &device_;
        const RenderPipeline &pipeline_;
        bool initialized_{false};
        std::map<MeshId, types::Mesh> meshes_;
        std::vector<std::unique_ptr<TextureImage>> images_;
        std::vector<vk::raii::Sampler> samplers_;
        std::vector<vk::raii::DescriptorPool> descriptorPools_;
        std::vector<MaterialResource> materials_;
        vk::raii::DeviceMemory fallbackParameterMemory_{nullptr};
        vk::raii::Buffer fallbackParameterBuffer_{nullptr};
        vk::raii::DescriptorSet fallbackDescriptorSet_{nullptr};
        uint64_t nextMeshId_{1};
        uint64_t nextMaterialId_{1};
    };
}

#endif // YORK_VISUAL_ASSETS_HXX
