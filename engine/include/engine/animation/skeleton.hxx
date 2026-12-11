#ifndef YORK_ENGINE_SKELETON_HXX
#define YORK_ENGINE_SKELETON_HXX

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <glm/glm.hpp>

#include "engine/animation/animation_clip.hxx"
#include "types/animation_data.hxx"
#include "types/vertex.hxx"

namespace york::engine {
    // Immutable joint hierarchy of one imported skin. Joint indices are the
    // source order the mesh's SkinVertex indices use.
    class Skeleton {
    public:
        // Throws std::invalid_argument for out-of-range or cyclic parents.
        explicit Skeleton(const types::SkinData &skin);

        [[nodiscard]] const std::string &name() const noexcept { return name_; }
        [[nodiscard]] std::size_t jointCount() const noexcept { return names_.size(); }
        [[nodiscard]] const std::string &jointName(uint32_t joint) const { return names_.at(joint); }
        [[nodiscard]] std::optional<uint32_t> parent(uint32_t joint) const { return parents_.at(joint); }
        [[nodiscard]] const JointTransform &rest(uint32_t joint) const { return rest_.at(joint); }
        [[nodiscard]] const glm::mat4 &inverseBind(uint32_t joint) const { return inverseBinds_.at(joint); }
        [[nodiscard]] const std::vector<JointTransform> &restPose() const noexcept { return rest_; }
        [[nodiscard]] std::optional<uint32_t> findJoint(std::string_view name) const;

        // Model-space matrix of every joint for a local pose (one entry per
        // joint): skeletonRoot * parent chain * local.
        void modelMatrices(std::span<const JointTransform> locals, std::span<glm::mat4> out) const;
        // modelMatrices times each joint's inverse bind matrix, what the
        // skinning sum multiplies bind-pose vertices with.
        void skinMatrices(std::span<const glm::mat4> model, std::span<glm::mat4> out) const;

    private:
        std::string name_;
        std::vector<std::string> names_;
        std::vector<std::optional<uint32_t>> parents_;
        std::vector<JointTransform> rest_;
        std::vector<glm::mat4> inverseBinds_;
        // Parents before children.
        std::vector<uint32_t> order_;
        glm::mat4 skeletonRoot_{1.0f};
        std::unordered_map<std::string, uint32_t> byName_;
    };

    // CPU source of a skinned mesh: bind-pose vertices, their influences, and
    // the skeleton they bind to. Shared by every MeshPart using the mesh.
    struct SkinnedMeshSource {
        std::shared_ptr<const Skeleton> skeleton;
        std::vector<types::Vertex> vertices;
        std::vector<types::SkinVertex> influences;
        // Triangle list over `vertices` (bind space), for surface queries
        // such as MeshPart HideUnder. May be empty.
        std::vector<uint32_t> indices;
    };

    // Linear blend skinning. `out` is resized to the source's vertex count.
    // A vertex with no influence keeps its bind-pose position.
    void skinVertices(const SkinnedMeshSource &source, std::span<const glm::mat4> skinMatrices,
                      std::vector<types::Vertex> &out, std::span<const types::Vertex> bindVertices = {});
}

#endif // YORK_ENGINE_SKELETON_HXX
