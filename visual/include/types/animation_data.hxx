#ifndef YORK_ANIMATION_DATA_HXX
#define YORK_ANIMATION_DATA_HXX

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

namespace york::types {
    // Per-vertex skin influences, parallel to MeshData::vertices. Joint
    // indices address the SkinData the mesh is drawn with; weights sum to 1.
    struct SkinVertex {
        glm::u16vec4 joints{0};
        glm::vec4 weights{0.0f};
    };

    static_assert(sizeof(SkinVertex) == 24);

    // One named shape a mesh can be blended toward (a glTF morph target): how
    // far each vertex it moves goes at weight 1. Vertices it leaves are absent.
    struct MorphTargetData {
        std::string name;
        std::vector<uint32_t> vertices; // MeshData::vertices, ascending
        std::vector<glm::vec3> offsets; // parallel to `vertices`
    };

    struct JointData {
        // The source node name. Animation channels and Animator bindings
        // address joints by this name.
        std::string name;
        // Index of the parent joint in the same SkinData, or nullopt for a
        // root joint (one whose parent node is not part of the skin).
        std::optional<uint32_t> parent;
        // Rest pose, local to the parent joint (or to skeletonParent).
        glm::vec3 translation{0.0f};
        glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
        glm::vec3 scale{1.0f};
        glm::mat4 inverseBind{1.0f};
    };

    struct SkinData {
        std::string name;
        // In the source's joint order, which is what SkinVertex indices use.
        // Parents need not come before children.
        std::vector<JointData> joints;
        // Global transform of the node root joints are posed under (Blender's
        // Armature object). glTF ignores the skinned mesh node's own
        // transform, so skinned vertices land in this asset's model space:
        // skeletonRoot * jointModel * inverseBind.
        glm::mat4 skeletonRoot{1.0f};
    };

    enum class AnimationInterpolation : uint8_t {
        Step,
        Linear,
        // Values hold (in-tangent, value, out-tangent) triplets per key.
        CubicSpline,
    };

    enum class AnimationProperty : uint8_t {
        Translation,
        Rotation,
        Scale,
        // Vertical field of view in radians (cameras).
        FieldOfView,
    };

    struct AnimationChannelData {
        // Node/joint/Instance name the channel animates.
        std::string target;
        AnimationProperty property{};
        AnimationInterpolation interpolation{AnimationInterpolation::Linear};
        std::vector<float> times;
        // xyz for Translation/Scale, xyzw quaternion for Rotation, x for
        // FieldOfView. Three entries per key for CubicSpline.
        std::vector<glm::vec4> values;
    };

    // Rest transform of an animated node in its source file. Motors are
    // driven by the clip's offset from this pose, not its absolute value.
    struct AnimationRestData {
        std::string target;
        glm::vec3 translation{0.0f};
        glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
        glm::vec3 scale{1.0f};
        // Rest global rotation of the node's parent in the file's model
        // space. Turns a parent-local offset into a model-space one.
        glm::quat parentRotation{1.0f, 0.0f, 0.0f, 0.0f};
    };

    struct AnimationClipData {
        std::string name;
        float duration{};
        std::vector<AnimationChannelData> channels;
        std::vector<AnimationRestData> rest;
    };
}

#endif // YORK_ANIMATION_DATA_HXX
