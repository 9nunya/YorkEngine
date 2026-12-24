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

#include "render/render_pipeline.hxx"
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
        // Identifies the load, for releasing everything it made at once.
        uint64_t bundle{};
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
        // Uploads the bundle's meshes and textures ahead of loadSceneData, which
        // then finds them done: about `budgetMilliseconds` of them a call (at
        // least one), so a large bundle costs many frames a little each. True
        // once there is nothing left to do ahead.
        [[nodiscard]] bool prepareSceneData(const std::shared_ptr<const types::VisualAssetBundle> &data,
                                            double budgetMilliseconds);
        void clear();
        // The caller guarantees no frame in flight still draws it.
        void releaseMesh(MeshId id) { meshes_.erase(id); }
        // Frees every mesh, material, texture and sampler one load made
        // (its handles). Same guarantee: nothing in flight uses them.
        void releaseSceneData(const SceneAssetHandles &handles);
        // Exchanges what two material slots hold (descriptor set, parameter
        // buffer, data) while both ids keep their numbers. Streaming loads a
        // new tier into a fresh slot, swaps it under the id parts already
        // reference, then releases the old tier through the slot it landed in.
        void swapMaterialResources(MaterialId a, MaterialId b);

        [[nodiscard]] const types::Mesh &mesh(MeshId id) const;
        [[nodiscard]] const types::SceneMaterialData &material(MaterialId id) const;
        [[nodiscard]] const vk::DescriptorSet &materialDescriptorSet(MaterialId id) const;
        // What the material uses of standard.frag (all but whether it is marked).
        [[nodiscard]] const RenderPipeline::SolidVariant &materialVariant(MaterialId id) const;
        [[nodiscard]] const vk::DescriptorSet &fallbackDescriptorSet() const
            { return *fallbackDescriptorSet_; }

    private:
        using ImageKey = std::tuple<uint32_t, types::TextureColorSpace, bool>;
        // A bundle on its way in: what prepareSceneData has made of it so far.
        struct Ahead {
            struct ReadyMesh {
                std::unique_ptr<types::Mesh> mesh;
                const types::MeshLodBuild *lods{};   // the levels it was made with
            };
            std::shared_ptr<const types::VisualAssetBundle> data;
            std::vector<ReadyMesh> meshes;
            std::vector<ImageKey> wanted;
            std::map<ImageKey, std::unique_ptr<TextureImage>> images;
            std::size_t nextImage{};
        };

        struct MaterialResource {
            types::SceneMaterialData data;
            vk::raii::DeviceMemory parameterMemory{nullptr};
            vk::raii::Buffer parameterBuffer{nullptr};
            vk::raii::DescriptorSet descriptorSet{nullptr};
            RenderPipeline::SolidVariant variant;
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
            std::map<ImageKey, size_t> &cache,
            Ahead &ahead);

        Device &device_;
        const RenderPipeline &pipeline_;
        bool initialized_{false};
        std::map<MeshId, std::unique_ptr<types::Mesh>> meshes_;
        std::vector<std::unique_ptr<TextureImage>> images_;
        std::vector<vk::raii::Sampler> samplers_;
        std::vector<vk::raii::DescriptorPool> descriptorPools_;
        std::vector<MaterialResource> materials_;
        vk::raii::DeviceMemory fallbackParameterMemory_{nullptr};
        vk::raii::Buffer fallbackParameterBuffer_{nullptr};
        vk::raii::DescriptorSet fallbackDescriptorSet_{nullptr};
        std::map<const types::VisualAssetBundle *, Ahead> ahead_;
        // What each load created beyond meshes and materials.
        struct BundleResources {
            std::vector<size_t> images;
            std::vector<size_t> samplers;
            std::vector<size_t> pools;
        };
        std::map<uint64_t, BundleResources> bundles_;
        uint64_t nextBundle_{1};
        uint64_t nextMeshId_{1};
        uint64_t nextMaterialId_{1};
    };
}

#endif // YORK_VISUAL_ASSETS_HXX
