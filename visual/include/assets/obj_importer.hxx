#ifndef YORK_OBJ_IMPORTER_HXX
#define YORK_OBJ_IMPORTER_HXX

#include <filesystem>

#include "assets/image_decode.hxx"
#include "types/scene_data.hxx"

namespace york::assets {
    class ObjImporter {
    public:
        // Imports static Wavefront geometry and its diffuse MTL materials into
        // CPU scene data; no Vulkan resources are created here.
        [[nodiscard]] types::VisualAssetBundle load(
            const std::filesystem::path &path,
            float aspectRatio = 4.0f / 3.0f,
            ImageStorage images = ImageStorage::Pixels) const;
    };
}

#endif // YORK_OBJ_IMPORTER_HXX
