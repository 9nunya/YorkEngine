#ifndef YORK_TEXTURE_DATA_HXX
#define YORK_TEXTURE_DATA_HXX

#include <cstdint>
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

    struct ImageData {
        std::string name;
        std::string mimeType;
        uint32_t width{};
        uint32_t height{};
        std::vector<uint8_t> rgbaPixels;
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
    };
}

#endif // YORK_TEXTURE_DATA_HXX
