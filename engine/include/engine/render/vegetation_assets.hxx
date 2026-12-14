#ifndef YORK_ENGINE_VEGETATION_ASSETS_HXX
#define YORK_ENGINE_VEGETATION_ASSETS_HXX

#include <span>
#include <string_view>

#include <glm/vec3.hpp>

#include "types/scene_data.hxx"

namespace york::engine {
    struct TreeCapsule {
        glm::vec3 a;
        glm::vec3 b;
        float radius;
    };

    struct TreeCollisionModel {
        glm::vec3 centre;
        std::vector<TreeCapsule> capsules;
    };

    [[nodiscard]] types::VisualAssetBundle loadBuiltinTree(std::string_view id);
    [[nodiscard]] std::span<const TreeCollisionModel> treeCollisionModels(std::string_view id);
}

#endif
