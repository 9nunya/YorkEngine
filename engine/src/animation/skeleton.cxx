#include "engine/animation/skeleton.hxx"

#include <cmath>
#include <functional>
#include <stdexcept>
#include <string_view>

#include <glm/gtc/quaternion.hpp>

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
        for (const uint32_t joint : order_)
            out[joint] = modelOf(locals[joint], parents_[joint] ? &out[*parents_[joint]] : nullptr);
    }

    glm::mat4 Skeleton::modelOf(const JointTransform &local, const glm::mat4 *parentModel) const {
        const glm::mat4 matrix = local.matrix();
        return parentModel != nullptr ? *parentModel * matrix : skeletonRoot_ * matrix;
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

    namespace {
        struct PositionHash {
            std::size_t operator()(const glm::vec3 &p) const noexcept {
                const std::hash<float> h;
                return h(p.x) * 73856093u ^ h(p.y) * 19349663u ^ h(p.z) * 83492791u;
            }
        };

        // Area-weighted normal of each welded point.
        std::vector<glm::vec3> surfaceNormals(const std::vector<types::Vertex> &vertices, const std::vector<uint32_t> &indices,
                                              const std::vector<uint32_t> &pointOf, const std::size_t points) {
            std::vector<glm::vec3> normals(points, glm::vec3{0.0f});
            for (std::size_t i = 0; i + 2 < indices.size(); i += 3) {
                const glm::vec3 &a = vertices[indices[i]].position;
                const glm::vec3 face = glm::cross(vertices[indices[i + 1]].position - a, vertices[indices[i + 2]].position - a);
                for (int k = 0; k < 3; ++k) normals[pointOf[indices[i + k]]] += face;
            }
            return normals;
        }
    }

    std::shared_ptr<const SkinnedMeshSource> morphed(const SkinnedMeshSource &source,
                                                     const std::span<const std::pair<std::string, float>> weights) {
        auto result = std::make_shared<SkinnedMeshSource>(source);
        for (const auto &[name, weight] : weights)
            if (!std::isfinite(weight)) throw std::invalid_argument("a morph weight must be finite");
        if (!source.morphs) return result;
        std::unordered_map<std::string_view, const types::MorphTargetData *> byName;
        for (const types::MorphTargetData &morph : *source.morphs) byName.emplace(morph.name, &morph);
        bool any = false;
        for (const auto &[name, weight] : weights) {
            const auto found = byName.find(name);
            if (found == byName.end() || weight == 0.0f) continue;
            const types::MorphTargetData &morph = *found->second;
            for (std::size_t i = 0; i < morph.vertices.size(); ++i) {
                result->vertices.at(morph.vertices[i]).position += morph.offsets[i] * weight;
            }
            any = true;
        }
        if (!any) return result;
        // Corners split for UVs or hard edges sit at one place: weld them, and
        // turn each authored normal by how its point's surface turned.
        std::unordered_map<glm::vec3, uint32_t, PositionHash> welded;
        welded.reserve(source.vertices.size());
        std::vector<uint32_t> pointOf(source.vertices.size());
        for (std::size_t i = 0; i < source.vertices.size(); ++i)
            pointOf[i] = welded.emplace(source.vertices[i].position, static_cast<uint32_t>(welded.size())).first->second;
        const auto before = surfaceNormals(source.vertices, source.indices, pointOf, welded.size());
        const auto after = surfaceNormals(result->vertices, source.indices, pointOf, welded.size());
        for (std::size_t i = 0; i < result->vertices.size(); ++i) {
            const glm::vec3 from = before[pointOf[i]], to = after[pointOf[i]];
            const float lengths = glm::length(from) * glm::length(to);
            if (from == to || !(lengths > 1.0e-20f)) continue;
            // The shortest turn; a surface folded right over has none to give.
            const glm::quat turn{1.0f + glm::dot(from, to) / lengths, glm::cross(from, to) / lengths};
            if (glm::dot(turn, turn) < 1.0e-6f) continue;
            const glm::quat rotation = glm::normalize(turn);
            types::Vertex &vertex = result->vertices[i];
            vertex.normal = glm::normalize(rotation * vertex.normal);
            vertex.tangent = glm::vec4{rotation * glm::vec3{vertex.tangent}, vertex.tangent.w};
        }
        return result;
    }
}
