#ifndef YORK_GLTF_IMPORTER_HXX
#define YORK_GLTF_IMPORTER_HXX

#include <cstddef>
#include <filesystem>
#include <span>
#include <string_view>

#include "assets/image_decode.hxx"
#include "types/scene_data.hxx"

namespace york::assets {
    class GltfImporter {
    public:
        // Imports the selected glTF scene into CPU data; no Vulkan resources are created here.
        [[nodiscard]] types::VisualAssetBundle load(
            const std::filesystem::path &path,
            float aspectRatio = 4.0f / 3.0f,
            ImageStorage images = ImageStorage::Pixels) const;
        [[nodiscard]] types::VisualAssetBundle loadGlb(
            std::span<const std::byte> bytes, std::string_view name) const;
    };
}

#endif // YORK_GLTF_IMPORTER_HXX
