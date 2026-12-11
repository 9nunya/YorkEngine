#include "engine/animation/skeleton.hxx"

#include <stdexcept>

namespace york::engine {
    Skeleton::Skeleton(const types::SkinData &skin)
        : name_{skin.name}, skeletonRoot_{skin.skeletonRoot} {
        const std::size_t count = skin.joints.size();
        if (count == 0)
            throw std::invalid_argument("skeleton '" + name_ + "' has no joints");
        names_.reserve(count);
        parents_.reserve(count);
        rest_.reserve(count);
        inverseBinds_.reserve(count);
        for (std::size_t index = 0; index < count; ++index) {
            const types::JointData &joint = skin.joints[index];
            if (joint.parent && *joint.parent >= count)
                throw std::invalid_argument("skeleton '" + name_ + "' joint '" + joint.name +
                                            "' has an invalid parent");
            names_.push_back(joint.name);
            parents_.push_back(joint.parent);
            rest_.push_back({joint.translation, glm::normalize(joint.rotation), joint.scale});
            inverseBinds_.push_back(joint.inverseBind);
            // A duplicate name keeps the first joint; bindings are by name.
            byName_.try_emplace(joint.name, static_cast<uint32_t>(index));
        }

        // Topological order so a single forward pass sees parents first.
        std::vector<uint8_t> state(count, 0);
        order_.reserve(count);
        const auto visit = [&](const auto &self, const uint32_t joint) -> void {
            if (state[joint] == 2)
                return;
            if (state[joint] == 1)
                throw std::invalid_argument("skeleton '" + name_ + "' has a cyclic joint hierarchy");
            state[joint] = 1;
            if (parents_[joint])
                self(self, *parents_[joint]);
            state[joint] = 2;
            order_.push_back(joint);
        };
        for (uint32_t joint = 0; joint < count; ++joint)
            visit(visit, joint);
    }

    std::optional<uint32_t> Skeleton::findJoint(const std::string_view name) const {
        if (const auto found = byName_.find(std::string{name}); found != byName_.end())
            return found->second;
        return std::nullopt;
    }

    void Skeleton::modelMatrices(const std::span<const JointTransform> locals,
                                 const std::span<glm::mat4> out) const {
        if (locals.size() != jointCount() || out.size() != jointCount())
            throw std::invalid_argument("skeleton pose size does not match its joint count");
        for (const uint32_t joint : order_) {
            const glm::mat4 local = locals[joint].matrix();
            out[joint] = parents_[joint] ? out[*parents_[joint]] * local : skeletonRoot_ * local;
        }
    }

    void Skeleton::skinMatrices(const std::span<const glm::mat4> model, const std::span<glm::mat4> out) const {
        if (model.size() != jointCount() || out.size() != jointCount())
            throw std::invalid_argument("skeleton matrix count does not match its joint count");
        for (std::size_t joint = 0; joint < model.size(); ++joint)
            out[joint] = model[joint] * inverseBinds_[joint];
    }

    void skinVertices(const SkinnedMeshSource &source, const std::span<const glm::mat4> skinMatrices,
                      std::vector<types::Vertex> &out, const std::span<const types::Vertex> bindVertices) {
        const std::size_t count = source.vertices.size();
        if (!bindVertices.empty() && bindVertices.size() != count)
            throw std::invalid_argument("skinned mesh bind vertices do not match its vertices");
        if (source.influences.size() != count)
            throw std::invalid_argument("skinned mesh influences do not match its vertices");
        out.resize(count);
        const std::size_t jointCount = skinMatrices.size();
        for (std::size_t index = 0; index < count; ++index) {
            const types::Vertex &bind = bindVertices.empty() ? source.vertices[index] : bindVertices[index];
            const types::SkinVertex &influence = source.influences[index];
            glm::mat4 blended{0.0f};
            float total = 0.0f;
            for (int slot = 0; slot < 4; ++slot) {
                const float weight = influence.weights[slot];
                const std::size_t joint = influence.joints[slot];
                if (weight <= 0.0f || joint >= jointCount)
                    continue;
                blended += skinMatrices[joint] * weight;
                total += weight;
            }
            types::Vertex &vertex = out[index];
            vertex = bind;
            if (total <= 1.0e-6f)
                continue;
            if (total < 0.999f || total > 1.001f)
                blended /= total;
            vertex.position = glm::vec3{blended * glm::vec4{bind.position, 1.0f}};
            // Uniform-scale skinning: the linear part transforms directions.
            const glm::mat3 linear{blended};
            const glm::vec3 normal = linear * bind.normal;
            const float normalLength = glm::length(normal);
            vertex.normal = normalLength > 1.0e-8f ? normal / normalLength : bind.normal;
            const glm::vec3 tangent = linear * glm::vec3{bind.tangent};
            const float tangentLength = glm::length(tangent);
            vertex.tangent = glm::vec4{tangentLength > 1.0e-8f ? tangent / tangentLength
                                                               : glm::vec3{bind.tangent},
                                       bind.tangent.w};
        }
    }
}
