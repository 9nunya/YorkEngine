#ifndef YORK_TEXTURE_DATA_HXX
#define YORK_TEXTURE_DATA_HXX

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <glm/glm.hpp>

namespace york::types {
    enum class TextureFilter {
        Nearest,
        Linear,
        NearestMipmapNearest,
        LinearMipmapNearest,
        NearestMipmapLinear,
        LinearMipmapLinear,
    };

    enum class TextureWrap {
        ClampToEdge,
        MirroredRepeat,
        Repeat,
    };

    enum class TextureColorSpace {
        Linear,
        Srgb,
    };

    enum class MaterialAlphaMode : uint32_t {
        Opaque,
        Mask,
        Blend,
    };

    struct TextureUvTransform {
        glm::vec2 offset{0.0f};
        glm::vec2 scale{1.0f};
        float rotation{};
    };

    struct TextureMips;

    struct ImageData {
        std::string name;
        std::string mimeType;
        uint32_t width{};
        uint32_t height{};
        std::vector<uint8_t> rgbaPixels;
        // Smaller copies made ahead of the upload, by TextureMipKind
        // (texture_mips.hxx). Null: the upload makes them itself.
        std::array<std::shared_ptr<const TextureMips>, 3> mips{};
        // The file the pixels come from (PNG, JPEG, ...), while they are not
        // decoded: for a game's pack, many times smaller than they are.
        std::vector<uint8_t> encoded{};
    };

    struct SamplerData {
        TextureFilter magFilter{TextureFilter::Linear};
        TextureFilter minFilter{TextureFilter::LinearMipmapLinear};
        TextureWrap wrapS{TextureWrap::Repeat};
        TextureWrap wrapT{TextureWrap::Repeat};
    };

    struct TextureData {
        uint32_t imageIndex{};
        std::optional<uint32_t> samplerIndex;
    };

    struct TextureBindingData {
        uint32_t imageIndex{};
        uint32_t samplerIndex{};
    };

    struct SceneMaterialData {
        std::string name;
        glm::vec4 baseColorFactor{1.0f};
        std::optional<uint32_t> baseColorTextureIndex;
        uint32_t baseColorTexCoord{};
        TextureUvTransform baseColorTransform{};
        float metallicFactor{1.0f};
        float roughnessFactor{1.0f};
        std::optional<uint32_t> metallicRoughnessTextureIndex;
        uint32_t metallicRoughnessTexCoord{};
        TextureUvTransform metallicRoughnessTransform{};
        std::optional<uint32_t> normalMapTextureIndex;
        uint32_t normalMapTexCoord{};
        TextureUvTransform normalMapTransform{};
        float normalScale{1.0f};
        std::optional<uint32_t> occlusionTextureIndex;
        uint32_t occlusionTexCoord{};
        TextureUvTransform occlusionTransform{};
        float occlusionStrength{1.0f};
        glm::vec3 emissiveFactor{0.0f};
        std::optional<uint32_t> emissiveTextureIndex;
        uint32_t emissiveTexCoord{};
        TextureUvTransform emissiveTransform{};

        // Legacy inputs retained for OBJ import compatibility. New materials
        // should use the metallic-roughness fields above.
        std::optional<uint32_t> shininessMapTextureIndex;
        std::optional<uint32_t> reflectionMapTextureIndex;
        MaterialAlphaMode alphaMode{MaterialAlphaMode::Opaque};
        float alphaCutoff{0.5f};
        bool unlit{};
        bool doubleSided{};
        // Thin plant matter that light passes through (lit from behind it
        // glows). Alpha-masked double-sided materials count as foliage too.
        bool foliage{};
        // Metres one repeat of the maps covers. 0 uses the mesh's own UVs;
        // above 0 the maps are laid in metres along each face (a 40 m road
        // repeats its asphalt every few metres instead of stretching one tile).
        float worldTileSize{0.0f};
        // 0..1: how much darker and glossier the surface turns when rain
        // soaks it (concrete and wood drink water; metal and glass do not).
        float porosity{0.5f};
        // Never wetted or puddled by the weather (signs, lamps, skin indoors).
        bool weatherproof{};
        // Metres of relief the height field in the normal map's alpha channel
        // spans, for parallax occlusion mapping. 0 leaves the surface flat
        // (and the alpha channel unread).
        float parallaxScale{0.0f};
        // A Terrain's layered ground (engine TerrainSurface): the three maps
        // are layer atlases and this table, which replaces the five UV
        // transforms in the shader's parameters, describes the layers.
        std::optional<std::array<glm::vec4, 10>> terrainLayers;
    };
}

#endif // YORK_TEXTURE_DATA_HXX
