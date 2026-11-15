#ifndef YORK_FRAGMENT_MATERIAL_PARAMS_HXX
#define YORK_FRAGMENT_MATERIAL_PARAMS_HXX

#include <cstdint>

#include <glm/glm.hpp>

namespace york::types {
    // std140 material record consumed by the built-in PBR fragment shader.
    // Keep this in a descriptor-backed buffer: five independent UV transforms
    // would exceed Vulkan's guaranteed push-constant budget once the model
    // matrix is included.
    struct alignas(16) TextureUvTransformParams {
        glm::vec4 scaleOffset{1.0f, 1.0f, 0.0f, 0.0f};
        glm::vec4 rotation{1.0f, 0.0f, 0.0f, 0.0f}; // cosine, sine, unused, unused
    };

    struct alignas(16) FragmentMaterialParams {
        glm::vec4 baseColorFactor{1.0f};
        glm::vec4 emissiveFactor{0.0f};
        float metallicFactor{1.0f};
        float roughnessFactor{1.0f};
        float normalScale{1.0f};
        float occlusionStrength{1.0f};
        float alphaCutoff{0.5f};
        uint32_t alphaMode{};
        uint32_t doubleSided{};
        uint32_t unlit{};
        glm::uvec4 textureTexCoordSets0{}; // base color, metal/rough, normal, occlusion
        glm::uvec4 textureTexCoordSets1{}; // emissive in x
        TextureUvTransformParams baseColorTransform{};
        TextureUvTransformParams metallicRoughnessTransform{};
        TextureUvTransformParams normalTransform{};
        TextureUvTransformParams occlusionTransform{};
        TextureUvTransformParams emissiveTransform{};
    };

    static_assert(sizeof(TextureUvTransformParams) == 32);
    static_assert(sizeof(FragmentMaterialParams) == 256);
    static_assert(offsetof(FragmentMaterialParams, baseColorFactor) == 0);
    static_assert(offsetof(FragmentMaterialParams, emissiveFactor) == 16);
    static_assert(offsetof(FragmentMaterialParams, metallicFactor) == 32);
    static_assert(offsetof(FragmentMaterialParams, alphaCutoff) == 48);
    static_assert(offsetof(FragmentMaterialParams, alphaMode) == 52);
    static_assert(offsetof(FragmentMaterialParams, doubleSided) == 56);
    static_assert(offsetof(FragmentMaterialParams, textureTexCoordSets0) == 64);
    static_assert(offsetof(FragmentMaterialParams, baseColorTransform) == 96);
    static_assert(offsetof(FragmentMaterialParams, emissiveTransform) == 224);
}

#endif // YORK_FRAGMENT_MATERIAL_PARAMS_HXX
