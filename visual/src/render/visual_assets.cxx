#include "render/visual_assets.hxx"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstring>
#include <iterator>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "render/device.hxx"
#include "render/render_pipeline.hxx"
#include "util/vulkan.hxx"

namespace york::render {
    namespace {
        constexpr uint32_t kMaterialTextureCount = 5;
        constexpr size_t kFallbackBaseColor = 0;
        constexpr size_t kFallbackMetallicRoughness = 1;
        constexpr size_t kFallbackNormal = 2;
        constexpr size_t kFallbackOcclusion = 3;
        constexpr size_t kFallbackEmissive = 4;

        [[nodiscard]] vk::Filter mapFilter(const types::TextureFilter filter) {
            switch (filter) {
                case types::TextureFilter::Nearest:
                case types::TextureFilter::NearestMipmapNearest:
                case types::TextureFilter::NearestMipmapLinear:
                    return vk::Filter::eNearest;
                case types::TextureFilter::Linear:
                case types::TextureFilter::LinearMipmapNearest:
                case types::TextureFilter::LinearMipmapLinear:
                    return vk::Filter::eLinear;
            }
            throw std::runtime_error("unsupported texture filter");
        }

        [[nodiscard]] vk::SamplerMipmapMode mapMipMode(const types::TextureFilter filter) {
            return filter == types::TextureFilter::NearestMipmapNearest ||
                   filter == types::TextureFilter::LinearMipmapNearest
                ? vk::SamplerMipmapMode::eNearest
                : vk::SamplerMipmapMode::eLinear;
        }

        [[nodiscard]] bool usesMipmaps(const types::TextureFilter filter) {
            return filter == types::TextureFilter::NearestMipmapNearest ||
                   filter == types::TextureFilter::LinearMipmapNearest ||
                   filter == types::TextureFilter::NearestMipmapLinear ||
                   filter == types::TextureFilter::LinearMipmapLinear;
        }

        [[nodiscard]] vk::SamplerAddressMode mapWrap(const types::TextureWrap wrap) {
            switch (wrap) {
                case types::TextureWrap::ClampToEdge: return vk::SamplerAddressMode::eClampToEdge;
                case types::TextureWrap::MirroredRepeat: return vk::SamplerAddressMode::eMirroredRepeat;
                case types::TextureWrap::Repeat: return vk::SamplerAddressMode::eRepeat;
            }
            throw std::runtime_error("unsupported texture wrap mode");
        }

        // "Skin", "skin_body", "HeadSkin"...: the name is the only mark a
        // glTF material carries that survives cooking.
        [[nodiscard]] bool isNamed(const std::string_view name, const std::string_view word) {
            std::string lower(name);
            std::ranges::transform(lower, lower.begin(),
                                   [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return lower.find(word) != std::string::npos;
        }

        [[nodiscard]] bool isSkinMaterial(const std::string_view name) { return isNamed(name, "skin"); }

        // Hair is cut out of cards as leaves are, so it is asked for by both:
        // its name, and a normal map, which holds the way its strands run.
        [[nodiscard]] bool isHairMaterial(const types::SceneMaterialData &data) {
            if (!data.normalMapTextureIndex) return false;
            // A word of its own ("Hair_long", "LongHair"), or a chair is hair too.
            const std::string &name = data.name;
            const auto is = [&](const std::size_t i, int (*kind)(int)) { return kind(static_cast<unsigned char>(name[i])) != 0; };
            for (std::size_t at = 0; at + 4 <= name.size(); ++at)
                if (isNamed(std::string_view{name}.substr(at, 4), "hair") &&
                    (at == 0 || !is(at - 1, std::isalpha) || (is(at, std::isupper) && is(at - 1, std::islower))))
                    return true;
            return false;
        }

        [[nodiscard]] types::FragmentMaterialParams buildMaterialParams(
            const types::SceneMaterialData &data) {
            const auto makeUv = [](const types::TextureUvTransform &transform) {
                const float cosine = std::cos(transform.rotation);
                const float sine = std::sin(transform.rotation);
                return types::TextureUvTransformParams{
                    .scaleOffset = {transform.scale.x, transform.scale.y,
                                    transform.offset.x, transform.offset.y},
                    .rotation = {cosine, sine, 0.0f, 0.0f},
                };
            };

            types::FragmentMaterialParams params{};
            params.baseColorFactor = data.baseColorFactor;
            // w: parallax relief depth in metres (0 = off).
            params.emissiveFactor = glm::vec4{data.emissiveFactor, std::clamp(data.parallaxScale, 0.0f, 0.5f)};
            params.metallicFactor = data.metallicFactor;
            params.roughnessFactor = data.roughnessFactor;
            params.normalScale = data.normalScale;
            params.occlusionStrength = data.occlusionStrength;
            params.alphaCutoff = data.alphaCutoff;
            params.alphaMode = static_cast<uint32_t>(data.alphaMode);
            params.doubleSided = data.doubleSided ? 1u : 0u;
            // 1 unlit, 2 foliage (transmits light), 3 skin (scatters light
            // under the surface), 5 hair (shines along its strands), 0 plain
            // lit. Skin and hair are any material named so.
            const bool foliage = data.foliage ||
                                 (data.doubleSided && data.alphaMode == types::MaterialAlphaMode::Mask);
            params.unlit = data.unlit ? 1u : isHairMaterial(data) ? 5u : foliage ? 2u : isSkinMaterial(data.name) ? 3u : 0u;
            params.textureTexCoordSets0 = {
                data.baseColorTexCoord,
                data.metallicRoughnessTexCoord,
                data.normalMapTexCoord,
                data.occlusionTexCoord,
            };
            params.textureTexCoordSets1.x = data.emissiveTexCoord;
            // y: metres per repeat (float bits), z: porosity (float bits),
            // w: flags (bit 0 weatherproof, bit 1 translucency map).
            params.textureTexCoordSets1.y = std::bit_cast<uint32_t>(std::max(data.worldTileSize, 0.0f));
            params.textureTexCoordSets1.z = std::bit_cast<uint32_t>(std::clamp(data.porosity, 0.0f, 1.0f));
            // Bit 1: a skin's occlusion map carries its translucency in G
            // (a separate map; a packed ORM's G is roughness).
            const bool translucencyMap = params.unlit == 3u && data.occlusionTextureIndex &&
                data.occlusionTextureIndex != data.metallicRoughnessTextureIndex;
            params.textureTexCoordSets1.w = (data.weatherproof ? 1u : 0u) | (translucencyMap ? 2u : 0u);
            params.baseColorTransform = makeUv(data.baseColorTransform);
            params.metallicRoughnessTransform = makeUv(data.metallicRoughnessTransform);
            params.normalTransform = makeUv(data.normalMapTransform);
            params.occlusionTransform = makeUv(data.occlusionTransform);
            params.emissiveTransform = makeUv(data.emissiveTransform);
            if (data.terrainLayers) {
                // 4: a Terrain's layered ground. Its layer table rides in the
                // UV transforms, which terrain does not use.
                const auto &t = *data.terrainLayers;
                params.unlit = 4u;
                params.baseColorTransform = {.scaleOffset = t[0], .rotation = t[1]};
                params.metallicRoughnessTransform = {.scaleOffset = t[2], .rotation = t[3]};
                params.normalTransform = {.scaleOffset = t[4], .rotation = t[5]};
                params.occlusionTransform = {.scaleOffset = t[6], .rotation = t[7]};
                params.emissiveTransform = {.scaleOffset = t[8], .rotation = t[9]};
            }
            return params;
        }

        void writeImageDescriptor(Device &device,
                                  const vk::DescriptorSet &set,
                                  const uint32_t binding,
                                  const vk::Sampler sampler,
                                  const vk::ImageView view) {
            const vk::DescriptorImageInfo imageInfo{
                .sampler = sampler,
                .imageView = view,
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            };
            const vk::WriteDescriptorSet write{
                .dstSet = set,
                .dstBinding = binding,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                .pImageInfo = &imageInfo,
            };
            device.getDevice().updateDescriptorSets(write, {});
        }

        void writeParameterDescriptor(Device &device,
                                      const vk::DescriptorSet &set,
                                      const uint32_t binding,
                                      const vk::Buffer buffer,
                                      const vk::DeviceSize byteSize) {
            const vk::DescriptorBufferInfo bufferInfo{
                .buffer = buffer,
                .offset = 0,
                .range = byteSize,
            };
            const vk::WriteDescriptorSet write{
                .dstSet = set,
                .dstBinding = binding,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eUniformBuffer,
                .pBufferInfo = &bufferInfo,
            };
            device.getDevice().updateDescriptorSets(write, {});
        }
    }

    VisualAssets::VisualAssets(Device &device, const RenderPipeline &pipeline)
        : device_{device}, pipeline_{pipeline} {}

    VisualAssets::~VisualAssets() = default;

    void VisualAssets::initialize() {
        if (initialized_)
            throw std::logic_error("VisualAssets is already initialized");
        createFallbackResources();
        initialized_ = true;
    }

    vk::raii::Sampler VisualAssets::createSampler(const types::SamplerData &data) const {
        const float maxLod = usesMipmaps(data.minFilter) ? VK_LOD_CLAMP_NONE : 0.0f;
        // A road seen along its length needs far more samples along it than
        // across: without them every ground texture smears at a grazing angle.
        // Point-sampled maps keep their hard texels.
        constexpr float kAnisotropy = 8.0f;
        const float anisotropy = usesMipmaps(data.minFilter) && mapFilter(data.minFilter) == vk::Filter::eLinear &&
                                         mapFilter(data.magFilter) == vk::Filter::eLinear
            ? std::min(kAnisotropy, device_.capabilities().maxSamplerAnisotropy)
            : 1.0f;
        return device_.getDevice().createSampler(vk::SamplerCreateInfo{
            .magFilter = mapFilter(data.magFilter),
            .minFilter = mapFilter(data.minFilter),
            .mipmapMode = mapMipMode(data.minFilter),
            .addressModeU = mapWrap(data.wrapS),
            .addressModeV = mapWrap(data.wrapT),
            .addressModeW = mapWrap(data.wrapT),
            .mipLodBias = 0.0f,
            .anisotropyEnable = anisotropy > 1.0f,
            .maxAnisotropy = anisotropy,
            .compareEnable = false,
            .compareOp = vk::CompareOp::eNever,
            .minLod = 0.0f,
            .maxLod = maxLod,
            .borderColor = vk::BorderColor::eFloatOpaqueBlack,
            .unnormalizedCoordinates = false,
        });
    }

    void VisualAssets::createFallbackResources() {
        const auto addFallback = [this](const glm::u8vec4 color,
                                        const char *name,
                                        const types::TextureColorSpace colorSpace,
                                        const bool normalMap = false) {
            types::ImageData image{
                .name = name,
                .mimeType = "image/raw-rgba",
                .width = 1,
                .height = 1,
                .rgbaPixels = {color.r, color.g, color.b, color.a},
            };
            images_.push_back(std::make_unique<TextureImage>(device_, image, colorSpace, normalMap));
        };

        samplers_.emplace_back(createSampler(types::SamplerData{}));
        addFallback({255, 255, 255, 255}, "Fallback base color",
                    types::TextureColorSpace::Srgb);
        addFallback({255, 255, 255, 255}, "Fallback metallic roughness",
                    types::TextureColorSpace::Linear);
        addFallback({128, 128, 255, 255}, "Fallback flat normal",
                    types::TextureColorSpace::Linear, true);
        addFallback({255, 255, 255, 255}, "Fallback occlusion",
                    types::TextureColorSpace::Linear);
        addFallback({255, 255, 255, 255}, "Fallback emissive",
                    types::TextureColorSpace::Srgb);

        types::FragmentMaterialParams fallbackParams{};
        fallbackParams.metallicFactor = 0.0f;
        fallbackParams.roughnessFactor = 1.0f;
        auto fallbackAllocation = util::vulkan::createBuffer(
            device_, sizeof(fallbackParams), vk::BufferUsageFlagBits::eUniformBuffer,
            vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
        fallbackParameterMemory_ = std::move(fallbackAllocation.memory);
        fallbackParameterBuffer_ = std::move(fallbackAllocation.buffer);
        void *mapped = fallbackParameterMemory_.mapMemory(0, sizeof(fallbackParams));
        std::memcpy(mapped, &fallbackParams, sizeof(fallbackParams));
        fallbackParameterMemory_.unmapMemory();

        const std::array poolSizes{
            vk::DescriptorPoolSize{
                .type = vk::DescriptorType::eCombinedImageSampler,
                .descriptorCount = kMaterialTextureCount,
            },
            vk::DescriptorPoolSize{
                .type = vk::DescriptorType::eUniformBuffer,
                .descriptorCount = 1,
            },
        };
        descriptorPools_.push_back(device_.getDevice().createDescriptorPool(
            vk::DescriptorPoolCreateInfo{
                .flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
                .maxSets = 1,
                .poolSizeCount = static_cast<uint32_t>(poolSizes.size()),
                .pPoolSizes = poolSizes.data(),
            }));
        const vk::DescriptorSetLayout layout = *pipeline_.getMaterialDescriptorSetLayout();
        auto sets = device_.getDevice().allocateDescriptorSets(vk::DescriptorSetAllocateInfo{
            .descriptorPool = *descriptorPools_.back(),
            .descriptorSetCount = 1,
            .pSetLayouts = &layout,
        });
        fallbackDescriptorSet_ = std::move(sets.front());
        for (uint32_t binding = 0; binding < kMaterialTextureCount; ++binding)
            writeImageDescriptor(device_, *fallbackDescriptorSet_, binding,
                                 *samplers_.front(), images_[binding]->view());
        writeParameterDescriptor(device_, *fallbackDescriptorSet_, 5,
                                 *fallbackParameterBuffer_, sizeof(fallbackParams));
    }

    types::FragmentMaterialParams VisualAssets::makeMaterialParams(
        const types::SceneMaterialData &data) const {
        return buildMaterialParams(data);
    }

    size_t VisualAssets::createTextureVariant(
        const types::VisualAssetBundle &data,
        const uint32_t imageIndex,
        const types::TextureColorSpace colorSpace,
        const bool normalMap,
        std::map<ImageKey, size_t> &cache,
        Ahead &ahead) {
        if (imageIndex >= data.images.size())
            throw std::out_of_range("material refers to an image that is not in the loaded scene");
        const auto key = std::tuple{imageIndex, colorSpace, normalMap};
        if (const auto found = cache.find(key); found != cache.end())
            return found->second;
        const size_t index = images_.size();
        if (const auto ready = ahead.images.find(key); ready != ahead.images.end()) {
            ready->second->copySome(std::chrono::steady_clock::time_point::max());   // what is left of it
            images_.push_back(std::move(ready->second));
            ahead.images.erase(ready);
        } else {
            images_.push_back(std::make_unique<TextureImage>(
                device_, data.images[imageIndex], colorSpace, normalMap));
        }
        cache.emplace(key, index);
        return index;
    }

    bool VisualAssets::prepareSceneData(const std::shared_ptr<const types::VisualAssetBundle> &data,
                                        const double budgetMilliseconds) {
        if (!initialized_ || !data)
            return true;
        using Clock = std::chrono::steady_clock;
        const auto until = Clock::now() + std::chrono::duration_cast<Clock::duration>(
            std::chrono::duration<double, std::milli>(budgetMilliseconds));
        const auto [entry, fresh] = ahead_.try_emplace(data.get());
        Ahead &ahead = entry->second;
        if (fresh) {
            ahead.data = data;
            const auto want = [&](const std::optional<uint32_t> texture, const types::TextureColorSpace space,
                                  const bool normalMap) {
                if (!texture || *texture >= data->textures.size())
                    return;
                const ImageKey key{data->textures[*texture].imageIndex, space, normalMap};
                if (std::get<0>(key) < data->images.size() && std::ranges::find(ahead.wanted, key) == ahead.wanted.end())
                    ahead.wanted.push_back(key);
            };
            for (const auto &material : data->materials) {
                want(material.baseColorTextureIndex, types::TextureColorSpace::Srgb, false);
                want(material.metallicRoughnessTextureIndex, types::TextureColorSpace::Linear, false);
                want(material.normalMapTextureIndex, types::TextureColorSpace::Linear, true);
                want(material.occlusionTextureIndex, types::TextureColorSpace::Linear, false);
                want(material.emissiveTextureIndex, types::TextureColorSpace::Srgb, false);
            }
        }
        try {
            while (ahead.meshes.size() < data->meshes.size() || ahead.nextImage < ahead.wanted.size()) {
                if (ahead.meshes.size() < data->meshes.size()) {
                    const types::MeshData &mesh = data->meshes[ahead.meshes.size()];
                    ahead.meshes.push_back({std::make_unique<types::Mesh>(mesh, device_), mesh.lodBuild.get()});
                } else {
                    const ImageKey &key = ahead.wanted[ahead.nextImage];
                    std::unique_ptr<TextureImage> &image = ahead.images[key];
                    if (!image)
                        image = std::make_unique<TextureImage>(device_, data->images[std::get<0>(key)],
                                                               std::get<1>(key), std::get<2>(key), TextureImage::InParts{});
                    if (image->copySome(until))
                        ++ahead.nextImage;
                }
                if (Clock::now() >= until)
                    break;
            }
        } catch (const std::exception &) {
            // loadSceneData meets the same fault, and says what it is.
            std::erase_if(ahead.images, [](const auto &one) { return one.second == nullptr; });
            return true;
        }
        return ahead.meshes.size() == data->meshes.size() && ahead.nextImage == ahead.wanted.size();
    }

    SceneAssetHandles VisualAssets::loadSceneData(const types::VisualAssetBundle &data) {
        if (!initialized_)
            throw std::logic_error("initialize VisualAssets before loading scene assets");
        if (data.meshes.size() > std::numeric_limits<uint64_t>::max() - nextMeshId_ ||
            data.materials.size() > std::numeric_limits<uint64_t>::max() - nextMaterialId_)
            throw std::length_error("scene asset count exceeds visual resource ID range");
        if (materials_.size() > std::numeric_limits<uint32_t>::max() ||
            data.materials.size() > std::numeric_limits<uint32_t>::max() - materials_.size() ||
            data.materials.size() > std::numeric_limits<uint32_t>::max() / kMaterialTextureCount)
            throw std::length_error("scene material count exceeds descriptor indexing limits");
        for (const auto &mesh : data.meshes)
            for (const auto &primitive : mesh.primitives)
                if (primitive.materialIndex && *primitive.materialIndex >= data.materials.size())
                    throw std::out_of_range("mesh primitive refers to a missing scene material");
        for (const auto &texture : data.textures) {
            if (texture.imageIndex >= data.images.size())
                throw std::out_of_range("scene texture refers to a missing image");
            if (texture.samplerIndex && *texture.samplerIndex >= data.samplers.size())
                throw std::out_of_range("scene texture refers to a missing sampler");
        }
        for (const auto &material : data.materials) {
            const std::optional<uint32_t> maps[]{
                material.baseColorTextureIndex,
                material.metallicRoughnessTextureIndex,
                material.normalMapTextureIndex,
                material.occlusionTextureIndex,
                material.emissiveTextureIndex,
            };
            for (const auto map : maps)
                if (map && *map >= data.textures.size())
                    throw std::out_of_range("scene material refers to a missing texture");
            const uint32_t texCoords[]{
                material.baseColorTexCoord,
                material.metallicRoughnessTexCoord,
                material.normalMapTexCoord,
                material.occlusionTexCoord,
                material.emissiveTexCoord,
            };
            for (const uint32_t texCoord : texCoords)
                if (texCoord > 1)
                    throw std::out_of_range("VisualAssets supports TEXCOORD_0 and TEXCOORD_1");
        }

        Ahead ahead;
        if (const auto found = ahead_.find(&data); found != ahead_.end()) {
            ahead = std::move(found->second);
            ahead_.erase(found);
        }
        // Whatever is made and not used may still be being copied to.
        const auto dropUnused = [&] {
            const bool unused = !ahead.images.empty() ||
                std::ranges::any_of(ahead.meshes, [](const auto &ready) { return ready.mesh != nullptr; });
            if (unused)
                device_.getDevice().waitIdle();
            ahead = {};
        };
        const size_t meshCountBefore = meshes_.size();
        const size_t imageCountBefore = images_.size();
        const size_t samplerCountBefore = samplers_.size();
        const size_t poolCountBefore = descriptorPools_.size();
        const size_t materialCountBefore = materials_.size();
        const uint64_t nextMeshIdBefore = nextMeshId_;
        const uint64_t nextMaterialIdBefore = nextMaterialId_;
        try {
            const size_t samplerOffset = samplers_.size();
            for (const auto &sampler : data.samplers)
                samplers_.emplace_back(createSampler(sampler));

            std::map<ImageKey, size_t> imageVariants;
            const auto resolveMap = [&](const std::optional<uint32_t> textureIndex,
                                        const types::TextureColorSpace colorSpace,
                                        const bool normalMap,
                                        const size_t fallbackImage) {
                if (!textureIndex)
                    return std::pair{*samplers_.front(), images_[fallbackImage]->view()};
                const auto &texture = data.textures.at(*textureIndex);
                const size_t image = createTextureVariant(
                    data, texture.imageIndex, colorSpace, normalMap, imageVariants, ahead);
                const size_t samplerIndex = texture.samplerIndex
                    ? samplerOffset + *texture.samplerIndex
                    : 0;
                return std::pair{*samplers_.at(samplerIndex), images_.at(image)->view()};
            };

            SceneAssetHandles handles;
            handles.meshes.reserve(data.meshes.size());
            const uint32_t materialOffset = static_cast<uint32_t>(materials_.size());
            for (size_t index = 0; index < data.meshes.size(); ++index) {
                const auto &meshData = data.meshes[index];
                std::unique_ptr<types::Mesh> mesh;
                if (index < ahead.meshes.size() && ahead.meshes[index].lods == meshData.lodBuild.get()) {
                    mesh = std::move(ahead.meshes[index].mesh);
                    mesh->offsetMaterials(materialOffset);
                } else {
                    mesh = std::make_unique<types::Mesh>(meshData, device_, materialOffset);
                }
                const MeshId id{nextMeshId_++};
                meshes_.emplace(id, std::move(mesh));
                handles.meshes.push_back(id);
            }

            handles.materials.reserve(data.materials.size());
            if (!data.materials.empty()) {
                const uint32_t materialCount = static_cast<uint32_t>(data.materials.size());
                const std::array poolSizes{
                    vk::DescriptorPoolSize{
                        .type = vk::DescriptorType::eCombinedImageSampler,
                        .descriptorCount = materialCount * kMaterialTextureCount,
                    },
                    vk::DescriptorPoolSize{
                        .type = vk::DescriptorType::eUniformBuffer,
                        .descriptorCount = materialCount,
                    },
                };
                descriptorPools_.push_back(device_.getDevice().createDescriptorPool(
                    vk::DescriptorPoolCreateInfo{
                        .flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
                        .maxSets = materialCount,
                        .poolSizeCount = static_cast<uint32_t>(poolSizes.size()),
                        .pPoolSizes = poolSizes.data(),
                    }));
                std::vector<vk::DescriptorSetLayout> layouts(
                    materialCount, *pipeline_.getMaterialDescriptorSetLayout());
                auto sets = device_.getDevice().allocateDescriptorSets(vk::DescriptorSetAllocateInfo{
                    .descriptorPool = *descriptorPools_.back(),
                    .descriptorSetCount = materialCount,
                    .pSetLayouts = layouts.data(),
                });

                for (size_t materialIndex = 0; materialIndex < data.materials.size(); ++materialIndex) {
                    const auto &materialData = data.materials[materialIndex];
                    MaterialResource resource;
                    resource.data = materialData;
                    resource.descriptorSet = std::move(sets[materialIndex]);
                    const types::FragmentMaterialParams params = makeMaterialParams(materialData);
                    resource.variant = {.kind = params.unlit, .maps = 0, .relief = params.emissiveFactor.w > 0.0f};
                    const std::array present{
                        materialData.baseColorTextureIndex, materialData.metallicRoughnessTextureIndex,
                        materialData.normalMapTextureIndex, materialData.occlusionTextureIndex,
                        materialData.emissiveTextureIndex};
                    for (std::size_t map = 0; map < present.size(); ++map)
                        resource.variant.maps |= present[map] ? 1u << map : 0u;
                    // A glow with no picture of its own still glows: the map bound there is white.
                    if (params.emissiveFactor.x > 0.0f || params.emissiveFactor.y > 0.0f || params.emissiveFactor.z > 0.0f)
                        resource.variant.maps |= 16u;
                    auto allocation = util::vulkan::createBuffer(
                        device_, sizeof(params), vk::BufferUsageFlagBits::eUniformBuffer,
                        vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
                    resource.parameterMemory = std::move(allocation.memory);
                    resource.parameterBuffer = std::move(allocation.buffer);
                    void *mapped = resource.parameterMemory.mapMemory(0, sizeof(params));
                    std::memcpy(mapped, &params, sizeof(params));
                    resource.parameterMemory.unmapMemory();

                    const auto [baseSampler, baseView] = resolveMap(
                        materialData.baseColorTextureIndex, types::TextureColorSpace::Srgb,
                        false, kFallbackBaseColor);
                    const auto [metallicSampler, metallicView] = resolveMap(
                        materialData.metallicRoughnessTextureIndex, types::TextureColorSpace::Linear,
                        false, kFallbackMetallicRoughness);
                    const auto [normalSampler, normalView] = resolveMap(
                        materialData.normalMapTextureIndex, types::TextureColorSpace::Linear,
                        true, kFallbackNormal);
                    const auto [occlusionSampler, occlusionView] = resolveMap(
                        materialData.occlusionTextureIndex, types::TextureColorSpace::Linear,
                        false, kFallbackOcclusion);
                    const auto [emissiveSampler, emissiveView] = resolveMap(
                        materialData.emissiveTextureIndex, types::TextureColorSpace::Srgb,
                        false, kFallbackEmissive);
                    const std::array samplers{baseSampler, metallicSampler, normalSampler,
                                              occlusionSampler, emissiveSampler};
                    const std::array views{baseView, metallicView, normalView,
                                           occlusionView, emissiveView};
                    for (uint32_t binding = 0; binding < kMaterialTextureCount; ++binding)
                        writeImageDescriptor(device_, *resource.descriptorSet, binding,
                                             samplers[binding], views[binding]);
                    writeParameterDescriptor(device_, *resource.descriptorSet, 5,
                                             *resource.parameterBuffer, sizeof(params));

                    handles.materials.push_back(MaterialId{nextMaterialId_++});
                    materials_.push_back(std::move(resource));
                }
            }
            BundleResources created;
            for (size_t index = imageCountBefore; index < images_.size(); ++index) created.images.push_back(index);
            for (size_t index = samplerCountBefore; index < samplers_.size(); ++index) created.samplers.push_back(index);
            for (size_t index = poolCountBefore; index < descriptorPools_.size(); ++index) created.pools.push_back(index);
            handles.bundle = nextBundle_++;
            bundles_.emplace(handles.bundle, std::move(created));
            dropUnused();
            return handles;
        } catch (...) {
            device_.getDevice().waitIdle();
            dropUnused();
            materials_.resize(materialCountBefore);
            while (descriptorPools_.size() > poolCountBefore)
                descriptorPools_.pop_back();
            while (samplers_.size() > samplerCountBefore)
                samplers_.pop_back();
            while (images_.size() > imageCountBefore)
                images_.pop_back();
            while (meshes_.size() > meshCountBefore)
                meshes_.erase(std::prev(meshes_.end()));
            nextMeshId_ = nextMeshIdBefore;
            nextMaterialId_ = nextMaterialIdBefore;
            throw;
        }
    }

    void VisualAssets::releaseSceneData(const SceneAssetHandles &handles) {
        for (const MeshId mesh : handles.meshes)
            meshes_.erase(mesh);
        // Material slots stay (ids are indices) but lose their GPU objects;
        // the sets go before the pool they came from.
        for (const MaterialId material : handles.materials) {
            if (material.value == 0 || material.value > materials_.size())
                continue;
            MaterialResource &resource = materials_[material.value - 1];
            resource.descriptorSet = nullptr;
            resource.parameterBuffer = nullptr;
            resource.parameterMemory = nullptr;
        }
        const auto found = bundles_.find(handles.bundle);
        if (found == bundles_.end())
            return;
        for (const size_t pool : found->second.pools)
            descriptorPools_[pool] = nullptr;
        for (const size_t image : found->second.images)
            images_[image].reset();
        for (const size_t sampler : found->second.samplers)
            samplers_[sampler] = nullptr;
        bundles_.erase(found);
    }

    void VisualAssets::swapMaterialResources(const MaterialId a, const MaterialId b) {
        for (const MaterialId id : {a, b})
            if (id.value == 0 || id.value > materials_.size())
                throw std::out_of_range("material ID is not owned by VisualAssets");
        if (a == b)
            return;
        std::swap(materials_[a.value - 1], materials_[b.value - 1]);
    }

    void VisualAssets::clear() {
        device_.getDevice().waitIdle();
        materials_.clear();
        meshes_.clear();
        ahead_.clear();
        fallbackDescriptorSet_ = nullptr;
        fallbackParameterBuffer_ = nullptr;
        fallbackParameterMemory_ = nullptr;
        descriptorPools_.clear();
        samplers_.clear();
        images_.clear();
        initialized_ = false;
        nextMeshId_ = 1;
        nextMaterialId_ = 1;
        bundles_.clear();
    }

    const types::Mesh &VisualAssets::mesh(const MeshId id) const {
        return *meshes_.at(id);
    }

    const types::SceneMaterialData &VisualAssets::material(const MaterialId id) const {
        if (id.value == 0 || id.value > materials_.size())
            throw std::out_of_range("material ID is not owned by VisualAssets");
        return materials_[id.value - 1].data;
    }

    const RenderPipeline::SolidVariant &VisualAssets::materialVariant(const MaterialId id) const {
        if (id.value == 0 || id.value > materials_.size())
            throw std::out_of_range("material ID is not owned by VisualAssets");
        return materials_[id.value - 1].variant;
    }

    const vk::DescriptorSet &VisualAssets::materialDescriptorSet(const MaterialId id) const {
        if (id.value == 0 || id.value > materials_.size())
            throw std::out_of_range("material ID is not owned by VisualAssets");
        return *materials_[id.value - 1].descriptorSet;
    }
}
