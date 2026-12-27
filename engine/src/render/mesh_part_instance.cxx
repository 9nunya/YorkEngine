#include "engine/render/mesh_part_instance.hxx"

#include <string>
#include <optional>
#include <bit>
#include <functional>
#include <queue>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace york::engine {
    MeshPartInstance::MeshPartInstance(render::MeshId mesh, std::string name)
        : BasePart{InstanceType::MeshPart, std::move(name)}, mesh_{mesh} {}

    // Per-particle state is in World space (inertia is World motion); what
    // reaches the vertices is each particle's offset from its skinned
    // position, in the part's model space.
    struct MeshPartInstance::Cloth {
        ClothSettings settings;
        std::vector<uint32_t> particleOf; // per vertex
        std::vector<uint32_t> seed;       // per particle: an outer vertex at its position
        std::vector<float> maxDistance;   // per particle, model units
        struct Edge { uint32_t a, b; float rest, shareA; };
        std::vector<Edge> edges;          // model units
        std::vector<glm::vec3> base;      // per vertex: skinned position, model space
        std::vector<glm::vec3> position, previous, target, normal, offset;
        std::vector<glm::vec3> goal, fall, substepGoal; // per-step scratch, kept to avoid reallocating
        // The bones of the body it is worn on, in the World: where each is
        // now, was at the last step, and is in this substep.
        struct Bone {
            uint32_t joint;
            float radius;     // round `middle`, in the joint's frame
            glm::vec3 middle;
            std::vector<glm::vec4> planes;
            uint32_t open; // a bit per plane: that way lies outside, not the next bone
            glm::vec3 position{0.0f}, before{0.0f}, at{0.0f};
            glm::quat rotation{1, 0, 0, 0}, rotationBefore{1, 0, 0, 0}, turned{1, 0, 0, 0};
            // Per particle, how deep it lies in this bone as it was made (0 or
            // less): hair may lie as close to its own head as it was cut.
            std::vector<float> made;
        };
        std::vector<Bone> bones;
        std::vector<uint32_t> near;  // the bones within reach of it in this step
        std::vector<uint32_t> meets; // per particle, a bit for each of those it may touch in this substep
        std::shared_ptr<const SkinnedMeshSource> bonesOf; // the body's mesh they were made from, before morphs
        glm::vec3 bonesSize{0.0f};
        bool bonesPlaced{false};
        std::vector<uint32_t> holder; // per particle: the held one it hangs from (itself: none)
        std::vector<float> length;    // per particle: how far from it along the mesh, model units
        std::size_t sewn{0};          // edges of the mesh itself; hang() adds ties after them
        std::optional<glm::vec4> floor; // n, d: World points with dot(n, x) > d are above it
        void hang(const std::vector<types::Vertex> &vertices);
        glm::vec3 origin{0.0f};
        glm::vec2 motion{0.0f};
        bool primed{false};
    };

    MeshPartInstance::~MeshPartInstance() {
        wearOn(nullptr);
        for (MeshPartInstance *wearer : wearers_) wearer->wornOn_ = nullptr;
    }

    void MeshPartInstance::wearOn(MeshPartInstance *body) {
        for (const MeshPartInstance *up = body; up != nullptr; up = up->wornOn_)
            if (up == this) throw std::invalid_argument("a part cannot be worn on itself");
        if (wornOn_ != nullptr) std::erase(wornOn_->wearers_, this);
        wornOn_ = body;
        wornSkeleton_ = nullptr;
        adopted_ = 0;
        if (body != nullptr) {
            body->wearers_.push_back(this);
            adoptPose();
        }
    }

    void MeshPartInstance::adoptPose() {
        if (wornOn_ == nullptr || !skin_ || !wornOn_->skin_) return;
        const Skeleton &theirs = *wornOn_->skin_->skeleton;
        if (wornSkeleton_ != &theirs || wornJoints_.size() != pose_.size()) {
            wornJoints_.clear();
            for (uint32_t joint = 0; joint < pose_.size(); ++joint)
                wornJoints_.push_back(theirs.findJoint(skin_->skeleton->jointName(joint)));
            wornSkeleton_ = &theirs;
            adopted_ = 0;
        }
        if (adopted_ == wornOn_->revisionClock_) return;
        for (uint32_t joint = 0; joint < pose_.size(); ++joint)
            if (const auto from = wornJoints_[joint]) setJointLocal(joint, wornOn_->pose_[*from]);
        adopted_ = wornOn_->revisionClock_;
    }

    void MeshPartInstance::setMesh(const render::MeshId mesh) {
        if (mesh_.value == mesh.value)
            return;
        mesh_ = mesh;
        VisualChanged.fire();
    }

    void MeshPartInstance::setMeshAsset(std::string assetId, const render::MeshId mesh,
                                        std::shared_ptr<const SkinnedMeshSource> skin) {
        meshAsset_ = std::move(assetId);
        // The skin first: the VisualChanged that setMesh fires must already
        // carry the deformed vertices of the new mesh, never the old ones.
        setSkin(std::move(skin));
        setMesh(mesh);
    }

    void MeshPartInstance::setSkin(std::shared_ptr<const SkinnedMeshSource> skin) {
        if (skin == skin_)
            return;
        skin_ = std::move(skin);
        unmorphed_.reset();
        wornSkeleton_ = nullptr; // joints are matched up again
        for (MeshPartInstance *wearer : wearers_) wearer->wornSkeleton_ = nullptr;
        boneHullsBuilt_ = false;
        boneHulls_.clear();
        pose_.clear();
        modelMatrices_.clear();
        skinMatrices_.clear();
        deformed_.clear();
        handVertices_.clear();
        handCurls_.clear();
        curlsDirty_ = false;
        hiders_.clear();
        hiddenCount_.clear();
        cloth_.reset();
        wounds_.reset(); // they name the old mesh's vertices
        woundGrid_.reset();
        if (skin_) {
            hiddenCount_.assign(skin_->vertices.size(), 0);
            pose_ = skin_->skeleton->restPose();
            modelMatrices_.resize(pose_.size());
            skinMatrices_.resize(pose_.size());
            localRevision_.assign(pose_.size(), ++revisionClock_);
            builtLocalRevision_.assign(pose_.size(), 0);
            builtParentRevision_.assign(pose_.size(), 0);
            modelRevision_.assign(pose_.size(), 0);
            matricesDirty_ = true;
            poseDirty_ = drawDirty_ = true;
            jointReach_.clear();
            restChanged();
            prepareSkin();
        } else {
            poseDirty_ = false;
            matricesDirty_ = false;
        }
        SkinChanged.fire();
        VisualChanged.fire();
    }

    void MeshPartInstance::setMorphs(const std::span<const std::pair<std::string, float>> weights) {
        if (!skin_)
            throw std::invalid_argument("only a skinned MeshPart has morphs");
        const std::shared_ptr<const SkinnedMeshSource> own = unmorphed_ ? unmorphed_ : skin_;
        if (weights.empty() && !unmorphed_)
            return;
        auto shaped = weights.empty() ? own : morphed(*own, weights);
        const std::vector<JointTransform> pose = pose_;
        setSkin(std::move(shaped));
        if (!weights.empty())
            unmorphed_ = own;
        for (uint32_t joint = 0; joint < pose.size(); ++joint) setJointLocal(joint, pose[joint]);
        updateSkinning();
    }

    std::optional<uint32_t> MeshPartInstance::findJoint(const std::string_view name) const {
        return skin_ ? skin_->skeleton->findJoint(name) : std::nullopt;
    }

    void MeshPartInstance::setJointLocal(const uint32_t joint, const JointTransform &local) {
        if (joint >= pose_.size())
            throw std::out_of_range("joint index is outside this MeshPart's skeleton");
        const auto finite = [](const glm::vec3 &v) {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
        };
        if (!finite(local.translation) || !finite(local.scale) ||
            !std::isfinite(local.rotation.w) || !finite(glm::vec3{local.rotation.x, local.rotation.y, local.rotation.z}))
            throw std::invalid_argument("joint transforms must be finite");
        JointTransform &current = pose_[joint];
        if (current.translation == local.translation && current.rotation == local.rotation &&
            current.scale == local.scale)
            return;
        current = local;
        localRevision_[joint] = ++revisionClock_;
        poseDirty_ = drawDirty_ = true;
        matricesDirty_ = true;
    }

    void MeshPartInstance::resetPose() {
        if (!skin_)
            return;
        pose_ = skin_->skeleton->restPose();
        std::fill(localRevision_.begin(), localRevision_.end(), ++revisionClock_);
        poseDirty_ = drawDirty_ = true;
        matricesDirty_ = true;
    }

    void MeshPartInstance::updateModelMatrices() {
        if (!matricesDirty_ || !skin_)
            return;
        // Parents come first, so each joint sees its parent's current matrix.
        for (const uint32_t joint : skin_->skeleton->order()) evaluateJoint(joint);
        matricesDirty_ = false;
    }

    // Rebuilds one joint's matrix if its local transform or its parent's matrix changed
    // since it was built. The parent must already be current.
    void MeshPartInstance::evaluateJoint(const uint32_t joint) {
        const auto parent = skin_->skeleton->parent(joint);
        const bool localChanged = builtLocalRevision_[joint] != localRevision_[joint];
        const bool parentChanged = parent && builtParentRevision_[joint] != modelRevision_[*parent];
        if (!localChanged && !parentChanged && modelRevision_[joint] != 0) return;
        modelMatrices_[joint] = skin_->skeleton->modelOf(pose_[joint], parent ? &modelMatrices_[*parent] : nullptr);
        builtLocalRevision_[joint] = localRevision_[joint];
        if (parent) builtParentRevision_[joint] = modelRevision_[*parent];
        modelRevision_[joint] = ++revisionClock_;
    }

    glm::mat4 MeshPartInstance::jointModelMatrix(const uint32_t joint) {
        if (joint >= pose_.size())
            throw std::out_of_range("joint index is outside this MeshPart's skeleton");
        if (matricesDirty_) {
            // Only this joint's ancestor chain (root first): other dirty joints stay pending.
            std::vector<uint32_t> chain{joint};
            for (auto up = skin_->skeleton->parent(joint); up; up = skin_->skeleton->parent(*up)) chain.push_back(*up);
            for (auto at = chain.rbegin(); at != chain.rend(); ++at) evaluateJoint(*at);
        }
        return modelMatrices_[joint];
    }

    PFrame MeshPartInstance::jointWorldPFrame(const uint32_t joint) {
        const glm::mat4 model = jointModelMatrix(joint);
        // The part's Size scales the mesh, so it scales joint positions too;
        // orientation drops any bone scale.
        const glm::vec3 position = glm::vec3{model[3]} * size();
        const glm::mat3 basis{glm::normalize(glm::vec3{model[0]}),
                              glm::normalize(glm::vec3{model[1]}),
                              glm::normalize(glm::vec3{model[2]})};
        return compose(worldPFrame(), PFrame{position, glm::normalize(glm::quat_cast(basis))});
    }

    void MeshPartInstance::bendHands() {
        // Curl is a bind-space edit. Moving bones alone cannot change it.
        if (curlsDirty_) {
            handVertices_ = skin_->vertices;
            for (const HandCurl &curl : handCurls_) {
                if (curl.amount <= 0.0f) continue;
                const glm::mat4 bind = glm::inverse(skin_->skeleton->inverseBind(curl.joint));
                const glm::mat4 inverse = glm::inverse(bind);
                for (std::size_t i = 0; i < handVertices_.size(); ++i) {
                    const auto &influence = skin_->influences[i];
                    float handWeight = 0.0f;
                    for (int slot = 0; slot < 4; ++slot)
                        if (influence.joints[slot] == curl.joint) handWeight += influence.weights[slot];
                    if (handWeight <= 0.0f) continue;
                    auto &vertex = handVertices_[i];
                    glm::vec3 local = glm::vec3{inverse * glm::vec4{vertex.position, 1.0f}};
                    // Local Y runs from wrist to fingertips. A softened hinge
                    // at the knuckles leaves the wrist and palm undisturbed.
                    const float bend = glm::smoothstep(0.045f, 0.105f, local.y) * curl.amount * handWeight;
                    const glm::quat rotation = glm::angleAxis(-1.35f * bend * curl.direction, glm::vec3{0, 0, 1});
                    const glm::vec3 pivot{0.0f, 0.065f, 0.0f};
                    local = pivot + rotation * (local - pivot);
                    vertex.position = glm::vec3{bind * glm::vec4{local, 1.0f}};
                    const glm::mat3 direction = glm::mat3{bind} * glm::mat3_cast(rotation) * glm::mat3{inverse};
                    vertex.normal = glm::normalize(direction * vertex.normal);
                    vertex.tangent = glm::vec4{glm::normalize(direction * glm::vec3{vertex.tangent}), vertex.tangent.w};
                }
            }
            curlsDirty_ = false;
        }
    }

    void MeshPartInstance::publishBind() {
        static std::atomic<std::uint64_t> keys{0};
        bendHands();
        const std::size_t count = skin_->vertices.size();
        auto bind = std::make_shared<render::SkinBind>();
        bind->key = ++keys;
        if (handVertices_.size() == count) {
            auto bent = std::make_shared<std::pair<std::shared_ptr<const SkinnedMeshSource>, std::vector<types::Vertex>>>(skin_, handVertices_);
            bind->vertices = bent->second;
            bind->owner = std::move(bent);
        } else {
            bind->vertices = skin_->vertices;
            bind->owner = skin_;
        }
        bind->influences = skin_->influences;
        if (std::ranges::any_of(hiddenCount_, [](const std::uint16_t covers) { return covers > 0; })) {
            bind->hidden.resize(count);
            for (std::size_t i = 0; i < std::min(count, hiddenCount_.size()); ++i) bind->hidden[i] = hiddenCount_[i] > 0;
        }
        jointReach_.assign(skin_->skeleton->jointCount(), -1.0f);
        rigidLow_ = glm::vec3{std::numeric_limits<float>::max()};
        rigidHigh_ = glm::vec3{std::numeric_limits<float>::lowest()};
        for (std::size_t i = 0; i < count; ++i) {
            const auto &weights = skin_->influences[i].weights;
            if (weights[0] <= 0.0f && weights[1] <= 0.0f && weights[2] <= 0.0f && weights[3] <= 0.0f) {
                rigidLow_ = glm::min(rigidLow_, bind->vertices[i].position);
                rigidHigh_ = glm::max(rigidHigh_, bind->vertices[i].position);
                continue;
            }
            for (int slot = 0; slot < 4; ++slot) {
                const std::size_t joint = skin_->influences[i].joints[slot];
                if (skin_->influences[i].weights[slot] <= 0.0f || joint >= jointReach_.size()) continue;
                const glm::vec3 local{skin_->skeleton->inverseBind(static_cast<uint32_t>(joint)) *
                                      glm::vec4{bind->vertices[i].position, 1.0f}};
                jointReach_[joint] = std::max(jointReach_[joint], glm::length(local));
            }
        }
        bind_ = std::move(bind);
    }

    void MeshPartInstance::prepareSkin() {
        if (!skinsOnGpu()) {
            updateSkinning();
            return;
        }
        if (bind_ == nullptr) publishBind();
        if (drawDirty_) {
            updateModelMatrices();
            skin_->skeleton->skinMatrices(modelMatrices_, skinMatrices_);
            // A blended vertex lies between where each of its joints would put it, and none
            // of them puts it further from itself than it rests.
            glm::vec3 lo = rigidLow_, hi = rigidHigh_;
            for (std::size_t joint = 0; joint < jointReach_.size(); ++joint) {
                if (jointReach_[joint] < 0.0f) continue;
                const glm::mat4 &model = modelMatrices_[joint];
                const float reach = jointReach_[joint] * std::max({glm::length(glm::vec3{model[0]}), glm::length(glm::vec3{model[1]}),
                                                                   glm::length(glm::vec3{model[2]})});
                lo = glm::min(lo, glm::vec3{model[3]} - reach);
                hi = glm::max(hi, glm::vec3{model[3]} + reach);
            }
            skinBounds_ = lo.x <= hi.x ? glm::vec4{(lo + hi) * 0.5f, 0.5f * glm::length(hi - lo)} : glm::vec4{0.0f};
            drawDirty_ = false;
        }
    }

    void MeshPartInstance::updateSkinning() {
        if (!poseDirty_ || !skin_)
            return;
        updateModelMatrices();
        skin_->skeleton->skinMatrices(modelMatrices_, skinMatrices_);
        const auto *before = deformed_.data();
        bendHands();
        skinVertices(*skin_, skinMatrices_, deformed_, handVertices_);
        if (cloth_) {
            cloth_->base.resize(deformed_.size());
            for (std::size_t i = 0; i < deformed_.size(); ++i) cloth_->base[i] = deformed_[i].position;
            applyCloth();
        }
        for (std::size_t i = 0; i < deformed_.size(); ++i) deformed_[i].color = vertexColor(i);
        poseDirty_ = false;
        // Only a reallocation changes what the render item points at; new
        // contents under the same span need no VisualScene refresh.
        if (deformed_.data() != before)
            VisualChanged.fire();
    }

    std::optional<uint32_t> MeshPartInstance::closestSkinVertex(const glm::vec3 point) {
        if (!skin_) return std::nullopt;
        updateSkinning();
        const glm::vec3 local = worldPFrame().inverse().transformPoint(point);
        float best = std::numeric_limits<float>::max();
        std::optional<uint32_t> result;
        for (uint32_t index = 0; index < deformed_.size(); ++index) {
            const glm::vec3 delta = deformed_[index].position * size() - local;
            const float distance = glm::dot(delta, delta);
            if (distance < best) { best = distance; result = index; }
        }
        return result;
    }

    std::vector<glm::vec3> MeshPartInstance::boneHullPoints(const uint32_t joint, const float minWeight) const {
        std::vector<glm::vec3> found;
        if (!skin_ || !skin_->skeleton) return found;
        const glm::mat4 &toBone = skin_->skeleton->inverseBind(joint);
        const std::size_t count = std::min(skin_->vertices.size(), skin_->influences.size());
        for (std::size_t index = 0; index < count; ++index) {
            const auto &influence = skin_->influences[index];
            float weight = 0.0f;
            for (int k = 0; k < 4; ++k)
                if (influence.joints[k] == joint) weight += influence.weights[k];
            if (weight < minWeight) continue;
            found.push_back(glm::vec3{toBone * glm::vec4{skin_->vertices[index].position, 1.0f}} * size());
        }
        if (found.size() <= 3) return found;
        // The extreme point along each of 26 directions (faces, corners, edges of a cube).
        std::vector<glm::vec3> hull;
        for (int x = -1; x <= 1; ++x)
            for (int y = -1; y <= 1; ++y)
                for (int z = -1; z <= 1; ++z) {
                    if (x == 0 && y == 0 && z == 0) continue;
                    const glm::vec3 direction = glm::normalize(glm::vec3{float(x), float(y), float(z)});
                    const glm::vec3 *best = &found.front();
                    float most = glm::dot(*best, direction);
                    for (const glm::vec3 &point : found) {
                        const float along = glm::dot(point, direction);
                        if (along > most) { most = along; best = &point; }
                    }
                    if (std::find(hull.begin(), hull.end(), *best) == hull.end()) hull.push_back(*best);
                }
        return hull;
    }

    const std::vector<MeshPartInstance::BoneHull> &MeshPartInstance::boneHulls() const {
        if (boneHullsBuilt_ && boneHullSize_ == size()) return boneHulls_;
        boneHulls_.clear();
        boneHullSize_ = size();
        boneHullsBuilt_ = true;
        if (!skin_ || !skin_->skeleton) return boneHulls_;
        const std::size_t joints = skin_->skeleton->jointCount();
        std::vector<std::vector<glm::vec3>> points(joints);
        const std::size_t count = std::min(skin_->vertices.size(), skin_->influences.size());
        for (std::size_t index = 0; index < count; ++index) {
            const auto &influence = skin_->influences[index];
            for (int k = 0; k < 4; ++k) {
                const uint32_t joint = influence.joints[k];
                if (influence.weights[k] < 0.5f || joint >= joints) continue;
                points[joint].push_back(glm::vec3{skin_->skeleton->inverseBind(joint) *
                                                  glm::vec4{skin_->vertices[index].position, 1.0f}} * size());
            }
        }
        // The 26 directions of a cube's faces, edges and corners.
        std::vector<glm::vec3> directions;
        for (int x = -1; x <= 1; ++x)
            for (int y = -1; y <= 1; ++y)
                for (int z = -1; z <= 1; ++z)
                    if (x != 0 || y != 0 || z != 0) directions.push_back(glm::normalize(glm::vec3{float(x), float(y), float(z)}));
        for (std::size_t joint = 0; joint < joints; ++joint) {
            if (points[joint].size() < 4) continue;
            BoneHull hull;
            hull.joint = static_cast<uint32_t>(joint);
            for (const glm::vec3 &point : points[joint]) hull.radius = std::max(hull.radius, glm::length(point));
            for (const glm::vec3 &direction : directions) {
                float most = -std::numeric_limits<float>::max();
                for (const glm::vec3 &point : points[joint]) most = std::max(most, glm::dot(point, direction));
                hull.planes.emplace_back(direction, most);
            }
            boneHulls_.push_back(std::move(hull));
        }
        return boneHulls_;
    }

    PFrame MeshPartInstance::skinVertexWorldPFrame(const uint32_t vertex) {
        updateSkinning();
        if (vertex >= deformed_.size()) throw std::out_of_range("skin vertex index is out of range");
        const auto &v = deformed_[vertex];
        const glm::vec3 normal = glm::normalize(v.normal / size());
        const glm::quat orientation = glm::rotation(glm::vec3{0.0f, 1.0f, 0.0f}, normal);
        return compose(worldPFrame(), PFrame{v.position * size(), orientation});
    }

    namespace {
        // Process-wide, so two parts never share an atlas.
        std::atomic<uint64_t> nextStainSurface{1};
    }

    void MeshPartInstance::stain(const glm::vec3 worldPoint, const float radius, const glm::vec3 color,
                                 const float amount, const float wetness, const float residue, const float clot,
                                 const float dryRate) {
        const auto finite = [](const glm::vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); };
        if (!finite(worldPoint) || !std::isfinite(radius) || radius <= 0.0f)
            throw std::invalid_argument("a stain needs a finite point and a positive radius");
        if (!finite(color) || glm::any(glm::lessThan(color, glm::vec3{0.0f})) ||
            glm::any(glm::greaterThan(color, glm::vec3{1.0f})))
            throw std::invalid_argument("stain colour components must be between 0 and 1");
        if (!std::isfinite(amount) || amount < 0.0f || amount > 1.0f ||
            !std::isfinite(wetness) || wetness < 0.0f || wetness > 1.0f)
            throw std::invalid_argument("stain amount and wetness must be between 0 and 1");
        if (!std::isfinite(residue) || residue < 0.0f || residue > 1.0f || !std::isfinite(clot) || clot < 0.0f ||
            clot > 1.0f || !std::isfinite(dryRate) || dryRate < 0.0f || dryRate > 0.1f)
            throw std::invalid_argument("stain residue and clot must be between 0 and 1, dry rate between 0 and 0.1");
        if (stainResolution() == 0 || pendingStains_.size() >= kMaxPendingStains)
            return;
        // Model space: the inverse of the transform the part is drawn with.
        const glm::mat4 world = glm::scale(worldPFrame().matrix(), size());
        glm::vec3 local{glm::inverse(world) * glm::vec4{worldPoint, 1.0f}};
        if (skin_) {
            // Onto the surface, just outside it: a hit on the body lies under
            // a garment's shell, and the splat weighs texels by whether they
            // face the impact, so a centre inside would stain nothing.
            updateSkinning();
            float best = std::numeric_limits<float>::max();
            const types::Vertex *closest = nullptr;
            for (const types::Vertex &vertex : deformed_) {
                const glm::vec3 delta = (vertex.position - local) * size();
                const float distance = glm::dot(delta, delta);
                if (distance < best) { best = distance; closest = &vertex; }
            }
            constexpr float kSnapReach = 0.08f; // m beyond the radius
            constexpr float kOutside = 0.002f;  // m off the surface
            if (closest != nullptr && std::sqrt(best) < radius + kSnapReach) {
                const glm::vec3 normal = closest->normal / size();
                const float length = glm::length(normal);
                local = closest->position;
                if (length > 1.0e-8f)
                    local += (normal / length) * kOutside / size();
            }
        }
        const bool wasEmpty = pendingStains_.empty() && !stainClear_;
        pendingStains_.push_back({.localPoint = local, .radius = radius, .color = color,
                                  .amount = amount, .wetness = wetness, .residue = residue, .clot = clot,
                                  .dryRate = dryRate});
        if (stainSurface_ == 0) {
            stainSurface_ = nextStainSurface.fetch_add(1);
            // The cached render item has to carry the new surface.
            VisualChanged.fire();
        }
        if (wasEmpty)
            StainsPending.fire();
    }

    void MeshPartInstance::clearStains() {
        pendingStains_.clear();
        if (stainSurface_ == 0 || stainClear_)
            return;
        stainClear_ = true;
        StainsPending.fire();
    }

    bool MeshPartInstance::takeStains(std::vector<render::StainImpact> &out) {
        out.insert(out.end(), pendingStains_.begin(), pendingStains_.end());
        pendingStains_.clear();
        return std::exchange(stainClear_, false);
    }

    namespace {
        // Calls with (primitive, first index, one past the last).
        template <typename Function>
        void eachPrimitive(const SkinnedMeshSource &skin, Function &&function) {
            if (skin.primitives.empty())
                return function(0u, std::size_t{0}, skin.indices.size());
            for (uint32_t p = 0; p < skin.primitives.size(); ++p) {
                const std::size_t first = std::min<std::size_t>(skin.primitives[p].firstIndex, skin.indices.size());
                function(p, first, std::min<std::size_t>(first + skin.primitives[p].indexCount, skin.indices.size()));
            }
        }
    }

    // The resting mesh's triangles by where they are, so laying a wound looks
    // at the few round it and not at all of them.
    struct MeshPartInstance::WoundGrid {
        static constexpr float kCell = 0.04f; // m
        glm::vec3 scale, low{std::numeric_limits<float>::max()};
        glm::ivec3 cells{1};
        float reach{0.0f}; // the farthest a triangle goes from its first corner
        std::vector<uint32_t> start, triangles;

        WoundGrid(const SkinnedMeshSource &skin, const glm::vec3 scale_) : scale{scale_} {
            glm::vec3 high{std::numeric_limits<float>::lowest()};
            for (const types::Vertex &vertex : skin.vertices) {
                low = glm::min(low, vertex.position * scale);
                high = glm::max(high, vertex.position * scale);
            }
            cells = glm::clamp(glm::ivec3{(high - low) / kCell} + 1, 1, 256);
            const std::size_t count = skin.indices.size() / 3;
            const auto corner = [&](const std::size_t t, const int k) { return skin.vertices[skin.indices[t * 3 + k]].position * scale; };
            start.assign(static_cast<std::size_t>(cells.x) * cells.y * cells.z + 1, 0);
            for (std::size_t t = 0; t < count; ++t) {
                const glm::vec3 a = corner(t, 0);
                reach = std::max({reach, glm::distance(a, corner(t, 1)), glm::distance(a, corner(t, 2))});
                ++start[index(cellOf(a)) + 1];
            }
            for (std::size_t c = 1; c < start.size(); ++c) start[c] += start[c - 1];
            triangles.resize(count);
            std::vector<uint32_t> next{start.begin(), start.end() - 1};
            for (std::size_t t = 0; t < count; ++t) triangles[next[index(cellOf(corner(t, 0)))]++] = static_cast<uint32_t>(t);
        }
        [[nodiscard]] glm::ivec3 cellOf(const glm::vec3 point) const {
            return glm::clamp(glm::ivec3{glm::floor((point - low) / kCell)}, glm::ivec3{0}, cells - 1);
        }
        [[nodiscard]] std::size_t index(const glm::ivec3 c) const {
            return (static_cast<std::size_t>(c.z) * cells.y + c.y) * cells.x + c.x;
        }
        // Every triangle that may come within `radius` of `point`, and some more.
        void near(const glm::vec3 point, const float radius, std::vector<uint32_t> &out) const {
            const glm::ivec3 from = cellOf(point - (radius + reach)), to = cellOf(point + (radius + reach));
            for (int z = from.z; z <= to.z; ++z)
                for (int y = from.y; y <= to.y; ++y)
                    for (int x = from.x; x <= to.x; ++x) {
                        const std::size_t c = index({x, y, z});
                        out.insert(out.end(), triangles.begin() + start[c], triangles.begin() + start[c + 1]);
                    }
        }
    };

    struct MeshPartInstance::SkinTopology {
        static constexpr uint32_t kNone = std::numeric_limits<uint32_t>::max();
        const SkinnedMeshSource *skin{};
        std::vector<uint32_t> across; // per triangle edge k (corner k to k + 1), the triangle beyond it
        std::vector<uint32_t> ofVertex; // a triangle each vertex is in

        explicit SkinTopology(const SkinnedMeshSource &source) : skin{&source} {
            const std::size_t count = source.indices.size() / 3;
            across.assign(count * 3, kNone);
            ofVertex.assign(source.vertices.size(), kNone);
            // Vertices split along UV seams are one place: welded by where they rest.
            struct Hash {
                std::size_t operator()(const glm::ivec3 &c) const noexcept {
                    return static_cast<std::size_t>(c.x) * 73856093u ^ static_cast<std::size_t>(c.y) * 19349663u ^
                           static_cast<std::size_t>(c.z) * 83492791u;
                }
            };
            std::unordered_map<glm::ivec3, uint32_t, Hash> places;
            places.reserve(source.vertices.size());
            std::vector<uint32_t> weld(source.vertices.size());
            glm::vec3 low{std::numeric_limits<float>::max()}, high{std::numeric_limits<float>::lowest()};
            for (const types::Vertex &vertex : source.vertices) low = glm::min(low, vertex.position), high = glm::max(high, vertex.position);
            const float step = std::max(glm::length(high - low), 1.0e-6f) * 2.0e-6f;
            for (std::size_t i = 0; i < weld.size(); ++i)
                weld[i] = places.try_emplace(glm::ivec3{glm::round((source.vertices[i].position - low) / step)},
                                             static_cast<uint32_t>(i)).first->second;
            std::unordered_map<uint64_t, uint32_t> edges;
            edges.reserve(count * 3);
            for (uint32_t t = 0; t < count; ++t)
                for (uint32_t k = 0; k < 3; ++k) {
                    ofVertex[source.indices[t * 3 + k]] = t;
                    const uint32_t a = weld[source.indices[t * 3 + k]], b = weld[source.indices[t * 3 + (k + 1) % 3]];
                    const uint64_t key = (static_cast<uint64_t>(std::min(a, b)) << 32) | std::max(a, b);
                    const auto [it, first] = edges.try_emplace(key, t * 3 + k);
                    if (first) continue;
                    if (it->second / 3 != t && across[it->second] == kNone) {
                        across[it->second] = t;
                        across[t * 3 + k] = it->second / 3;
                    }
                }
        }
    };

    const MeshPartInstance::SkinTopology &MeshPartInstance::topology() const {
        if (!topology_ || topology_->skin != skin_.get()) topology_ = std::make_shared<const SkinTopology>(*skin_);
        return *topology_;
    }

    void MeshPartInstance::prepareSkinPoints() {
        if (!skin_) return;
        adoptPose();
        updateModelMatrices();
        skinMatrices_.resize(pose_.size());
        skin_->skeleton->skinMatrices(modelMatrices_, skinMatrices_);
    }

    glm::vec3 MeshPartInstance::skinCorner(const uint32_t vertex, glm::vec3 *normal) const {
        const types::Vertex &rest = skin_->vertices[vertex];
        glm::vec3 position = rest.position, facing = rest.normal;
        if (vertex < skin_->influences.size()) {
            const types::SkinVertex &influence = skin_->influences[vertex];
            glm::mat4 blend{0.0f};
            float total = 0.0f;
            for (int k = 0; k < 4; ++k)
                if (influence.weights[k] > 0.0f && influence.joints[k] < skinMatrices_.size()) {
                    blend += skinMatrices_[influence.joints[k]] * influence.weights[k];
                    total += influence.weights[k];
                }
            if (total > 1.0e-4f) {
                position = glm::vec3{blend * glm::vec4{position, 1.0f}} / total;
                facing = glm::mat3{blend} * facing;
            }
        }
        const PFrame world = worldPFrame();
        if (normal != nullptr) *normal = world.rotation * (facing / size());
        return world.position + world.rotation * (position * size());
    }

    MeshPartInstance::SkinPlace MeshPartInstance::skinPlace(const SkinPoint &point) const {
        SkinPlace place;
        glm::vec3 facing{0.0f};
        for (int k = 0; k < 3; ++k) {
            glm::vec3 normal;
            place.position += skinCorner(skin_->indices[point.triangle * 3 + static_cast<uint32_t>(k)], &normal) * point.weights[k];
            facing += normal * point.weights[k];
        }
        const float length = glm::length(facing);
        if (length > 1.0e-8f) place.normal = facing / length;
        return place;
    }

    std::optional<MeshPartInstance::SkinPoint> MeshPartInstance::skinPointAtVertex(const uint32_t vertex) const {
        if (!skin_ || vertex >= skin_->vertices.size()) return std::nullopt;
        const uint32_t triangle = topology().ofVertex[vertex];
        if (triangle == SkinTopology::kNone) return std::nullopt;
        // Just inside the triangle: a point on a corner has no edge to leave by.
        SkinPoint point{triangle, glm::vec3{0.1f}};
        for (int k = 0; k < 3; ++k)
            if (skin_->indices[triangle * 3 + static_cast<uint32_t>(k)] == vertex) point.weights[k] = 0.8f;
        return point;
    }

    std::optional<MeshPartInstance::SkinPoint> MeshPartInstance::skinPointNear(const uint32_t joint, const glm::vec3 worldPoint,
                                                                               const float reach) const {
        if (!skin_ || skin_->indices.empty() || joint >= skinMatrices_.size()) return std::nullopt;
        if (!woundGrid_ || woundGrid_->scale != size())
            const_cast<MeshPartInstance *>(this)->woundGrid_ = std::make_shared<const WoundGrid>(*skin_, size());
        // Where that joint's skin rests: the pose taken back out.
        const PFrame world = worldPFrame();
        const glm::vec3 local = (glm::conjugate(world.rotation) * (worldPoint - world.position)) / size();
        const glm::vec3 at = glm::vec3{glm::inverse(skinMatrices_[joint]) * glm::vec4{local, 1.0f}} * size();
        std::vector<uint32_t> near;
        woundGrid_->near(at, reach, near);
        std::optional<SkinPoint> found;
        float best = reach * reach;
        for (const uint32_t triangle : near) {
            const auto corner = [&](const uint32_t k) { return skin_->vertices[skin_->indices[triangle * 3 + k]].position * size(); };
            const glm::vec3 a = corner(0), ab = corner(1) - a, ac = corner(2) - a, ap = at - a;
            // The foot of the perpendicular, kept in the triangle (near enough at its corners).
            const float d00 = glm::dot(ab, ab), d01 = glm::dot(ab, ac), d11 = glm::dot(ac, ac);
            const float d20 = glm::dot(ap, ab), d21 = glm::dot(ap, ac), area = d00 * d11 - d01 * d01;
            if (!(area > 1.0e-16f)) continue;
            glm::vec3 w;
            w.y = std::clamp((d11 * d20 - d01 * d21) / area, 0.02f, 0.96f);
            w.z = std::clamp((d00 * d21 - d01 * d20) / area, 0.02f, 0.96f);
            w.x = 1.0f - w.y - w.z;
            if (w.x < 0.02f) {
                const float scale = 0.98f / (w.y + w.z);
                w.y *= scale, w.z *= scale, w.x = 0.02f;
            }
            const glm::vec3 away = a + ab * w.y + ac * w.z - at;
            const float distance = glm::dot(away, away);
            if (distance < best) best = distance, found = SkinPoint{triangle, w};
        }
        return found;
    }

    bool MeshPartInstance::walkSkin(SkinPoint &point, glm::vec3 &direction, const float distance) const {
        const SkinTopology &mesh = topology();
        float left = distance;
        for (int crossings = 0; crossings < 24; ++crossings) {
            const uint32_t base = point.triangle * 3;
            const std::array corner{skinCorner(skin_->indices[base], nullptr), skinCorner(skin_->indices[base + 1], nullptr),
                                    skinCorner(skin_->indices[base + 2], nullptr)};
            const glm::vec3 ab = corner[1] - corner[0], ac = corner[2] - corner[0];
            const glm::vec3 cross = glm::cross(ab, ac);
            const float doubled = glm::length(cross);
            if (!(doubled > 1.0e-12f)) return false;
            const glm::vec3 n = cross / doubled;
            const glm::vec3 flat = direction - n * glm::dot(direction, n);
            const float along = glm::length(flat);
            if (along < 1.0e-5f) return false;
            const glm::vec3 d = flat / along;
            // How the corner weights change per metre along d.
            glm::vec3 rate;
            rate.y = glm::dot(glm::cross(d, ac), n) / doubled;
            rate.z = glm::dot(glm::cross(ab, d), n) / doubled;
            rate.x = -rate.y - rate.z;
            float exit = left;
            int leaving = -1; // the corner whose weight runs out: the edge facing it is crossed
            for (int k = 0; k < 3; ++k)
                if (rate[k] < -1.0e-6f && point.weights[k] / -rate[k] < exit) exit = std::max(point.weights[k] / -rate[k], 0.0f), leaving = k;
            point.weights += rate * exit;
            direction = d;
            if (leaving < 0) return true;
            left -= exit;
            const uint32_t next = mesh.across[base + static_cast<uint32_t>((leaving + 1) % 3)];
            const glm::vec3 at = corner[0] * point.weights.x + corner[1] * point.weights.y + corner[2] * point.weights.z;
            point.weights = glm::max(point.weights, glm::vec3{1.0e-4f});
            point.weights /= point.weights.x + point.weights.y + point.weights.z;
            if (next == SkinTopology::kNone) return false;
            // The same place in the triangle beyond.
            const std::array far{skinCorner(skin_->indices[next * 3], nullptr), skinCorner(skin_->indices[next * 3 + 1], nullptr),
                                 skinCorner(skin_->indices[next * 3 + 2], nullptr)};
            const glm::vec3 u = far[1] - far[0], v = far[2] - far[0], m = glm::cross(u, v), p = at - far[0];
            const float size2 = glm::dot(m, m);
            if (!(size2 > 1.0e-20f)) return false;
            glm::vec3 w;
            w.y = glm::dot(glm::cross(p, v), m) / size2;
            w.z = glm::dot(glm::cross(u, p), m) / size2;
            w.x = 1.0f - w.y - w.z;
            w = glm::max(w, glm::vec3{1.0e-4f});
            const SkinPoint before = point;
            point = SkinPoint{next, w / (w.x + w.y + w.z)};
            // A valley between the two: each would send it back to the other.
            const glm::vec3 over = m / std::sqrt(size2);
            const glm::vec3 beyond = d - over * glm::dot(d, over);
            const glm::vec3 inward = (far[0] + far[1] + far[2]) / 3.0f - at;
            if (glm::dot(beyond, inward) <= 0.0f && glm::dot(beyond, beyond) < 0.05f) {
                point = before;
                return false;
            }
        }
        return true;
    }

    uint32_t MeshPartInstance::trianglePrimitive(const uint32_t triangle) const {
        uint32_t result = 0;
        if (skin_)
            eachPrimitive(*skin_, [&](const uint32_t primitive, const std::size_t first, const std::size_t last) {
                if (std::size_t{triangle} * 3 >= first && std::size_t{triangle} * 3 < last) result = primitive;
            });
        return result;
    }

    void MeshPartInstance::stainAt(const SkinPoint &point, const float radius, const glm::vec3 color, const float amount,
                                   const float wetness, const float residue, const float clot, const float dryRate) {
        if (!skin_ || stainResolution() == 0 || pendingStains_.size() >= kMaxPendingStains || !(radius > 0.0f)) return;
        const SkinPlace place = skinPlace(point);
        const PFrame world = worldPFrame();
        const glm::vec3 local = (glm::conjugate(world.rotation) * (place.position + place.normal * 0.002f - world.position)) / size();
        const bool wasEmpty = pendingStains_.empty() && !stainClear_;
        pendingStains_.push_back({.localPoint = local, .radius = radius, .color = color, .amount = std::clamp(amount, 0.0f, 1.0f),
                                  .wetness = std::clamp(wetness, 0.0f, 1.0f), .residue = residue, .clot = clot, .dryRate = dryRate});
        if (stainSurface_ == 0) {
            stainSurface_ = nextStainSurface.fetch_add(1);
            VisualChanged.fire();
        }
        if (wasEmpty) StainsPending.fire();
    }

    uint32_t MeshPartInstance::skinVertexPrimitive(const uint32_t vertex) const {
        uint32_t result = 0;
        if (skin_)
            eachPrimitive(*skin_, [&](const uint32_t primitive, const std::size_t first, const std::size_t last) {
                const auto begin = skin_->indices.begin();
                if (std::find(begin + first, begin + last, vertex) != begin + last) result = primitive;
            });
        return result;
    }

    glm::vec3 MeshPartInstance::restDirection(const uint32_t vertex, const glm::vec3 worldDirection) {
        updateSkinning();
        if (!skin_ || vertex >= skin_->influences.size()) throw std::out_of_range("skin vertex index is out of range");
        glm::mat3 turn{0.0f};
        for (int slot = 0; slot < 4; ++slot)
            turn += skin_->influences[vertex].weights[slot] * glm::mat3{skinMatrices_[skin_->influences[vertex].joints[slot]]};
        const glm::vec3 local = glm::transpose(glm::mat3{worldPFrame().matrix()}) * worldDirection;
        const glm::vec3 rest = glm::transpose(turn) * local; // a rotation, near enough
        const float length = glm::length(rest);
        return length > 1.0e-6f ? rest / length : glm::vec3{0.0f, -1.0f, 0.0f};
    }

    void MeshPartInstance::setWounds(std::shared_ptr<const render::WoundSheet> sheet, const std::span<const Wound> wounds,
                                     const std::span<const uint32_t> resolutions) {
        if (!skin_ || skin_->indices.empty()) throw std::invalid_argument("SetWounds requires a skinned mesh");
        if (!sheet && !wounds.empty()) throw std::invalid_argument("wounds need their images");
        if (resolutions.empty()) throw std::invalid_argument("wounds need a resolution");
        for (const uint32_t resolution : resolutions)
            if (resolution < 16 || resolution > 4096)
                throw std::invalid_argument("a wound resolution must be between 16 and 4096 texels");
        if (!sheet) {
            if (wounds_) { wounds_.reset(); VisualChanged.fire(); }
            return;
        }
        if (woundSurface_ == 0) woundSurface_ = nextStainSurface.fetch_add(1);
        auto layer = std::make_shared<render::WoundLayer>();
        layer->surface = woundSurface_;
        layer->revision = wounds_ ? wounds_->revision + 1 : 1;
        layer->sheet = std::move(sheet);
        layer->surfaces.resize(std::max<std::size_t>(1, skin_->primitives.size()));

        const glm::vec3 scale = size();
        const std::vector<types::Vertex> &rest = skin_->vertices;
        if (!woundGrid_ || woundGrid_->scale != scale) woundGrid_ = std::make_shared<const WoundGrid>(*skin_, scale);
        const WoundGrid &grid = *woundGrid_;
        std::vector<uint32_t> near;
        for (const Wound &wound : wounds) {
            if (wound.vertex >= rest.size()) throw std::out_of_range("skin vertex index is out of range");
            const auto finite = [](const float v) { return std::isfinite(v); };
            if (!finite(wound.size.x) || !finite(wound.size.y) || wound.size.x <= 0.0f || wound.size.y <= 0.0f ||
                !finite(wound.angle) || !finite(wound.shift) || !finite(wound.amount) || !finite(wound.wetness) ||
                !finite(wound.relief) || !finite(glm::dot(wound.down, wound.down)) || !finite(glm::dot(wound.cell, wound.cell)))
                throw std::invalid_argument("a wound's numbers must be finite and its size positive");
            const glm::vec3 at = rest[wound.vertex].position * scale;
            const glm::vec3 own = glm::normalize(rest[wound.vertex].normal / scale);
            // The way the surface faces round it, not at one vertex.
            constexpr float kRound = 0.025f; // m
            glm::vec3 out = own * 1.0e-3f;
            near.clear();
            grid.near(at, kRound, near);
            for (const uint32_t triangle : near)
                for (uint32_t k = 0; k < 3; ++k) {
                    const types::Vertex &vertex = rest[skin_->indices[triangle * 3 + k]];
                    const glm::vec3 delta = vertex.position * scale - at;
                    const glm::vec3 normal = vertex.normal / scale;
                    if (glm::dot(delta, delta) < kRound * kRound && glm::dot(normal, own) > 0.0f) out += glm::normalize(normal);
                }
            out = glm::normalize(out);
            glm::vec3 down = wound.down - out * glm::dot(wound.down, out);
            if (glm::dot(down, down) < 1.0e-6f)
                down = std::abs(out.y) < 0.9f ? glm::vec3{0, -1, 0} - out * -out.y : glm::vec3{0, 0, 1} - out * out.z;
            down = glm::angleAxis(wound.angle, out) * glm::normalize(down);
            const render::WoundMark mark{
                .centre = at + down * wound.shift, .halfSize = wound.size * 0.5f, .across = glm::cross(out, down), .down = down,
                .depth = 0.015f + 0.3f * std::min(wound.size.x, wound.size.y) + 0.12f * std::max(wound.size.x, wound.size.y), .cell = wound.cell,
                .amount = std::clamp(wound.amount, 0.0f, 1.0f), .wetness = std::clamp(wound.wetness, 0.0f, 1.0f),
                .relief = wound.relief};
            for (uint32_t p = 0; p < layer->surfaces.size(); ++p)
                if (!wound.primitive || *wound.primitive == p) layer->surfaces[p].marks.push_back(mark);
        }
        // The triangles each surface's marks touch, and only the marks that do.
        eachPrimitive(*skin_, [&](const uint32_t primitive, const std::size_t first, const std::size_t last) {
            auto &surface = layer->surfaces[primitive];
            surface.resolution = resolutions[std::min<std::size_t>(primitive, resolutions.size() - 1)];
            if (surface.marks.empty()) return;
            std::vector<bool> used(surface.marks.size());
            std::vector<uint32_t> touched;
            for (std::size_t m = 0; m < surface.marks.size(); ++m) {
                const render::WoundMark &mark = surface.marks[m];
                const glm::vec3 half{mark.halfSize, mark.depth};
                const glm::mat3 frame = glm::transpose(glm::mat3{mark.across, mark.down, glm::cross(mark.down, mark.across)});
                near.clear();
                grid.near(mark.centre, glm::length(half), near);
                for (const uint32_t triangle : near) {
                    const std::size_t i = std::size_t{triangle} * 3;
                    if (i < first || i + 2 >= last) continue;
                    glm::vec3 low = frame * (rest[skin_->indices[i]].position * scale - mark.centre), high = low;
                    if (glm::any(glm::greaterThan(glm::abs(low), half + grid.reach))) continue;
                    for (std::size_t k = 1; k < 3; ++k) {
                        const glm::vec3 q = frame * (rest[skin_->indices[i + k]].position * scale - mark.centre);
                        low = glm::min(low, q);
                        high = glm::max(high, q);
                    }
                    if (glm::all(glm::lessThan(low, half)) && glm::all(glm::greaterThan(high, -half))) {
                        used[m] = true;
                        touched.push_back(triangle);
                    }
                }
            }
            std::ranges::sort(touched);
            touched.erase(std::unique(touched.begin(), touched.end()), touched.end());
            for (const uint32_t triangle : touched)
                surface.indices.insert(surface.indices.end(), &skin_->indices[triangle * 3], &skin_->indices[triangle * 3] + 3);
            std::size_t m = 0;
            std::erase_if(surface.marks, [&](const render::WoundMark &) { return !used[m++]; });
        });
        wounds_ = std::move(layer);
        VisualChanged.fire();
    }

    uint32_t MeshPartInstance::stainResolution() const noexcept {
        return stainResolution_.value_or(skin_ ? 512u : 256u);
    }

    void MeshPartInstance::setStainResolution(const uint32_t resolution) {
        if (resolution != 0 && (resolution < 16 || resolution > 4096))
            throw std::invalid_argument("StainResolution must be 0 (off) or between 16 and 4096 texels");
        if (stainResolution_ == resolution)
            return;
        stainResolution_ = resolution;
        VisualChanged.fire();
    }

    float MeshPartInstance::stainAbsorbency() const noexcept {
        return stainAbsorbency_.value_or(cloth_ ? 0.5f : 0.15f);
    }

    void MeshPartInstance::setStainAbsorbency(const float absorbency) {
        if (!std::isfinite(absorbency) || absorbency < 0.0f || absorbency > 1.0f)
            throw std::invalid_argument("StainAbsorbency must be between 0 and 1");
        if (stainAbsorbency_ == absorbency)
            return;
        stainAbsorbency_ = absorbency;
        VisualChanged.fire();
    }

    void MeshPartInstance::setHandCurl(const std::string_view name, const float amount, const float direction) {
        if (!skin_) throw std::invalid_argument("SetHandCurl requires a skinned mesh");
        if (!std::isfinite(amount) || amount < 0.0f || amount > 1.0f)
            throw std::invalid_argument("hand curl must be between 0 and 1");
        if (direction != -1.0f && direction != 1.0f)
            throw std::invalid_argument("hand curl direction must be -1 or 1");
        const auto joint = findJoint(name);
        if (!joint) throw std::invalid_argument("hand joint was not found");
        for (auto &curl : handCurls_) {
            if (curl.joint == *joint) {
                if (curl.amount != amount || curl.direction != direction) {
                    curl.amount = amount;
                    curl.direction = direction;
                    curlsDirty_ = true;
        restChanged();
                    poseDirty_ = drawDirty_ = true;
                }
                return;
            }
        }
        handCurls_.push_back({*joint, amount, direction});
        curlsDirty_ = true;
        restChanged();
        poseDirty_ = drawDirty_ = true;
    }

    glm::vec4 MeshPartInstance::vertexColor(const std::size_t index) const {
        glm::vec4 color{1.0f};
        // A negative alpha is the hidden-skin flag standard.frag discards on
        // (vertex colours are float; real vertex alpha is never negative).
        if (index < hiddenCount_.size() && hiddenCount_[index] > 0) color.a = -1.0f;
        return color;
    }

    void MeshPartInstance::refreshColors() {
        restChanged();
        for (std::size_t i = 0; i < deformed_.size(); ++i) deformed_[i].color = vertexColor(i);
    }

    std::size_t MeshPartInstance::hideUnder(const MeshPartInstance &garment, const float reach) {
        if (!skin_ || !garment.skin_)
            throw std::invalid_argument("HideUnder needs two skinned MeshParts");
        if (&garment == this)
            throw std::invalid_argument("a MeshPart cannot hide under itself");
        if (!std::isfinite(reach) || reach <= 0.0f || reach > 0.5f)
            throw std::invalid_argument("HideUnder reach must be in (0, 0.5] metres");
        if (garment.skin_->skeleton->jointCount() != skin_->skeleton->jointCount())
            throw std::invalid_argument("HideUnder needs a garment on the same skeleton");
        showHidden(&garment);

        // A skin vertex is covered when the line along its normal, from just
        // under the skin out to `reach`, crosses a garment triangle (bind
        // space). Triangles are bucketed in a grid over their bounds so each
        // line tests only its neighbours. Exact at the garment's edges: the
        // hidden patch stops where the cloth stops.
        constexpr float under = 0.004f;
        const auto &cloth = garment.skin_->vertices;
        const auto &indices = garment.skin_->indices;
        if (indices.size() < 3)
            throw std::invalid_argument("HideUnder needs a garment with triangles");
        const float cell = std::max(reach, 0.02f);
        const auto cellOf = [cell](const glm::vec3 &p) {
            return glm::ivec3{glm::floor(p / cell)};
        };
        const auto key = [](const glm::ivec3 c) {
            return (static_cast<uint64_t>(c.x & 0x1FFFFF) << 42) | (static_cast<uint64_t>(c.y & 0x1FFFFF) << 21) |
                   static_cast<uint64_t>(c.z & 0x1FFFFF);
        };
        std::unordered_map<uint64_t, std::vector<uint32_t>> grid;
        for (uint32_t t = 0; t + 2 < indices.size(); t += 3) {
            const glm::vec3 a = cloth[indices[t]].position, b = cloth[indices[t + 1]].position,
                            c = cloth[indices[t + 2]].position;
            const glm::ivec3 lo = cellOf(glm::min(a, glm::min(b, c))), hi = cellOf(glm::max(a, glm::max(b, c)));
            for (int x = lo.x; x <= hi.x; ++x)
                for (int y = lo.y; y <= hi.y; ++y)
                    for (int z = lo.z; z <= hi.z; ++z) grid[key({x, y, z})].push_back(t);
        }
        // Moller-Trumbore: does the segment origin + dir * [0, length] hit
        // triangle t (either side)?
        const auto crosses = [&](const glm::vec3 &origin, const glm::vec3 &dir, const float length, const uint32_t t) {
            const glm::vec3 a = cloth[indices[t]].position, b = cloth[indices[t + 1]].position,
                            c = cloth[indices[t + 2]].position;
            const glm::vec3 e1 = b - a, e2 = c - a, h = glm::cross(dir, e2);
            const float det = glm::dot(e1, h);
            if (std::abs(det) < 1e-12f) return false;
            const float inv = 1.0f / det;
            const glm::vec3 s = origin - a;
            const float u = glm::dot(s, h) * inv;
            if (u < 0.0f || u > 1.0f) return false;
            const glm::vec3 q = glm::cross(s, e1);
            const float v = glm::dot(dir, q) * inv;
            if (v < 0.0f || u + v > 1.0f) return false;
            const float distance = glm::dot(e2, q) * inv;
            return distance >= 0.0f && distance <= length;
        };

        std::vector<uint32_t> covered;
        const auto &skin = skin_->vertices;
        std::vector<uint32_t> candidates;
        for (uint32_t i = 0; i < skin.size(); ++i) {
            const float length = glm::length(skin[i].normal);
            if (length < 1e-6f) continue;
            const glm::vec3 n = skin[i].normal / length;
            const glm::vec3 origin = skin[i].position - n * under;
            const glm::vec3 end = origin + n * (reach + under);
            const glm::ivec3 lo = cellOf(glm::min(origin, end)), hi = cellOf(glm::max(origin, end));
            candidates.clear();
            for (int x = lo.x; x <= hi.x; ++x)
                for (int y = lo.y; y <= hi.y; ++y)
                    for (int z = lo.z; z <= hi.z; ++z)
                        if (const auto it = grid.find(key({x, y, z})); it != grid.end())
                            candidates.insert(candidates.end(), it->second.begin(), it->second.end());
            for (const uint32_t t : candidates)
                if (crosses(origin, n, reach + under, t)) { covered.push_back(i); break; }
        }
        for (const uint32_t i : covered) ++hiddenCount_[i];
        const std::size_t count = covered.size();
        hiders_.emplace_back(&garment, std::move(covered));
        refreshColors();
        return count;
    }

    void MeshPartInstance::showHidden(const MeshPartInstance *garment) {
        bool changed = false;
        for (auto it = hiders_.begin(); it != hiders_.end();) {
            if (garment == nullptr || it->first == garment) {
                for (const uint32_t i : it->second)
                    if (i < hiddenCount_.size() && hiddenCount_[i] > 0) --hiddenCount_[i];
                it = hiders_.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
        if (changed) refreshColors();
    }

    bool MeshPartInstance::skinVertexHidden(const uint32_t vertex) const noexcept {
        return vertex < hiddenCount_.size() && hiddenCount_[vertex] > 0;
    }

    std::size_t MeshPartInstance::hiddenVertexCount() const noexcept {
        return static_cast<std::size_t>(std::count_if(hiddenCount_.begin(), hiddenCount_.end(),
                                                      [](uint16_t c) { return c > 0; }));
    }

    bool MeshPartInstance::enableCloth(const ClothSettings &settings) {
        if (!skin_) throw std::invalid_argument("EnableCloth requires a skinned mesh");
        const auto &vertices = skin_->vertices;
        const auto &indices = skin_->indices;
        if (indices.size() < 3) throw std::invalid_argument("EnableCloth needs a mesh with triangles");
        bool anyFree = false, anyOuter = false;
        for (const auto &v : vertices) {
            anyFree = anyFree || v.uv1.x > 1.0e-4f;
            anyOuter = anyOuter || v.uv1.y > 0.5f;
        }
        if (!anyFree) {
            cloth_.reset();
            return false;
        }
        auto cloth = std::make_unique<Cloth>();
        const auto outer = [&](const uint32_t i) { return !anyOuter || vertices[i].uv1.y > 0.5f; };

        // One particle per distinct outer position (UV seams and normal
        // splits duplicate vertices; they must move together).
        constexpr float weld = 1.0e-4f;
        const auto quantize = [](const glm::vec3 &p, const float cell) {
            const glm::ivec3 c{glm::floor(p / cell)};
            return (static_cast<uint64_t>(c.x & 0x1FFFFF) << 42) | (static_cast<uint64_t>(c.y & 0x1FFFFF) << 21) |
                   static_cast<uint64_t>(c.z & 0x1FFFFF);
        };
        constexpr uint32_t none = std::numeric_limits<uint32_t>::max();
        cloth->particleOf.assign(vertices.size(), none);
        std::unordered_map<uint64_t, uint32_t> welded;
        for (uint32_t i = 0; i < vertices.size(); ++i) {
            if (!outer(i)) continue;
            const uint64_t key = quantize(vertices[i].position, weld);
            auto [it, inserted] = welded.try_emplace(key, static_cast<uint32_t>(cloth->seed.size()));
            if (inserted) {
                cloth->seed.push_back(i);
                cloth->maxDistance.push_back(std::max(0.0f, vertices[i].uv1.x));
            } else {
                // The tightest of the duplicates wins: a pin is a pin.
                cloth->maxDistance[it->second] = std::min(cloth->maxDistance[it->second], std::max(0.0f, vertices[i].uv1.x));
            }
            cloth->particleOf[i] = it->second;
        }
        if (cloth->seed.empty()) {
            cloth_.reset();
            return false;
        }
        // The inner shell and rims ride on the nearest outer particle.
        constexpr float cell = 0.02f;
        std::unordered_map<uint64_t, std::vector<uint32_t>> grid;
        for (uint32_t p = 0; p < cloth->seed.size(); ++p)
            grid[quantize(vertices[cloth->seed[p]].position, cell)].push_back(p);
        for (uint32_t i = 0; i < vertices.size(); ++i) {
            if (cloth->particleOf[i] != none) continue;
            const glm::vec3 at = vertices[i].position;
            const glm::ivec3 c{glm::floor(at / cell)};
            float best = std::numeric_limits<float>::max();
            uint32_t chosen = none;
            for (int reach = 1; reach <= 3 && chosen == none; ++reach)
                for (int x = -reach; x <= reach; ++x)
                    for (int y = -reach; y <= reach; ++y)
                        for (int z = -reach; z <= reach; ++z) {
                            const glm::ivec3 k = c + glm::ivec3{x, y, z};
                            const uint64_t key = (static_cast<uint64_t>(k.x & 0x1FFFFF) << 42) |
                                                 (static_cast<uint64_t>(k.y & 0x1FFFFF) << 21) |
                                                 static_cast<uint64_t>(k.z & 0x1FFFFF);
                            const auto it = grid.find(key);
                            if (it == grid.end()) continue;
                            for (const uint32_t p : it->second) {
                                const glm::vec3 d = vertices[cloth->seed[p]].position - at;
                                const float distance = glm::dot(d, d);
                                if (distance < best) { best = distance; chosen = p; }
                            }
                        }
            if (chosen == none) {
                // Far from any outer surface: its own pinned particle.
                chosen = static_cast<uint32_t>(cloth->seed.size());
                cloth->seed.push_back(i);
                cloth->maxDistance.push_back(0.0f);
            }
            cloth->particleOf[i] = chosen;
        }
        // Edges of the outer surface's triangles.
        std::unordered_set<uint64_t> seen;
        for (std::size_t t = 0; t + 2 < indices.size(); t += 3) {
            const uint32_t corner[3] = {indices[t], indices[t + 1], indices[t + 2]};
            if (!outer(corner[0]) || !outer(corner[1]) || !outer(corner[2])) continue;
            for (int e = 0; e < 3; ++e) {
                uint32_t a = cloth->particleOf[corner[e]], b = cloth->particleOf[corner[(e + 1) % 3]];
                if (a == b) continue;
                if (a > b) std::swap(a, b);
                if (!seen.insert((static_cast<uint64_t>(a) << 32) | b).second) continue;
                const bool freeA = cloth->maxDistance[a] > 1.0e-4f;
                const bool freeB = cloth->maxDistance[b] > 1.0e-4f;
                if (!freeA && !freeB) continue;
                const float rest = glm::length(vertices[cloth->seed[a]].position - vertices[cloth->seed[b]].position);
                const float shareA = freeA == freeB ? 0.5f : static_cast<float>(freeA);
                cloth->edges.push_back({a, b, rest, shareA});
            }
        }
        const std::size_t count = cloth->seed.size();
        cloth->position.resize(count);
        cloth->previous.resize(count);
        cloth->target.resize(count);
        cloth->normal.resize(count);
        cloth->offset.assign(count, glm::vec3{0.0f});
        cloth->goal.resize(count);
        cloth->fall.resize(count);
        if (cloth_) cloth->floor = cloth_->floor;
        cloth_ = std::move(cloth);
        setClothSettings(settings);
        poseDirty_ = drawDirty_ = true;
        updateSkinning();
        // The default StainAbsorbency follows whether the part is cloth.
        if (!stainAbsorbency_ || gpuSkinning_) VisualChanged.fire();
        return true;
    }

    void MeshPartInstance::disableCloth() {
        if (!cloth_) return;
        cloth_.reset();
        poseDirty_ = drawDirty_ = true;
        if (!stainAbsorbency_ || gpuSkinning_) VisualChanged.fire();
    }

    std::size_t MeshPartInstance::clothParticleCount() const noexcept { return cloth_ ? cloth_->seed.size() : 0; }

    glm::vec2 MeshPartInstance::clothMotion() const noexcept { return cloth_ ? cloth_->motion : glm::vec2{0.0f}; }

    MeshPartInstance::ClothSettings MeshPartInstance::clothSettings() const {
        return cloth_ ? cloth_->settings : ClothSettings{};
    }

    void MeshPartInstance::setClothSettings(const ClothSettings &settings) {
        const auto in = [](const float v, const float lo, const float hi) { return std::isfinite(v) && v >= lo && v <= hi; };
        if (!in(settings.maxDistanceScale, 0.0f, 10.0f) || !in(settings.gravity, -100.0f, 100.0f) ||
            !in(settings.damping, 0.0f, 1.0f) || !in(settings.inertia, 0.0f, 1.0f) || !in(settings.shape, 0.0f, 1.0f) ||
            !in(settings.stretch, 0.0f, 1.0f) || !in(settings.backstop, 0.0f, 1.0f) || !in(settings.bodyMargin, 0.0f, 0.1f) || !in(settings.compression, 0.0f, 1.0f) || settings.iterations < 1 || settings.iterations > 16)
            throw std::invalid_argument("invalid cloth settings");
        if (!cloth_) return;
        Cloth &c = *cloth_;
        // How deep it lay in its own head was measured with the margin.
        if (settings.bodyMargin != c.settings.bodyMargin) c.bonesOf.reset();
        c.settings = settings;
        if (settings.strands && c.holder.empty() && skin_) {
            c.sewn = c.edges.size();
            c.hang(skin_->vertices);
        } else if (!settings.strands && !c.holder.empty()) {
            c.edges.resize(c.sewn);
            c.holder.clear();
            c.length.clear();
        }
    }

    // Finds what every free particle hangs from: the nearest held one along the
    // mesh. A piece nothing holds is first tied to the piece nearest to it.
    void MeshPartInstance::Cloth::hang(const std::vector<types::Vertex> &vertices) {
        const std::size_t count = seed.size();
        constexpr float far = std::numeric_limits<float>::max();
        const auto at = [&](const std::size_t p) { return vertices[seed[p]].position; };
        std::vector<std::vector<std::pair<uint32_t, float>>> beside(count);
        for (const Edge &edge : edges) {
            beside[edge.a].emplace_back(edge.b, edge.rest);
            beside[edge.b].emplace_back(edge.a, edge.rest);
        }
        length.assign(count, far);
        holder.resize(count);
        using Entry = std::pair<float, uint32_t>;
        std::priority_queue<Entry, std::vector<Entry>, std::greater<>> open;
        for (uint32_t p = 0; p < count; ++p) {
            holder[p] = p;
            if (maxDistance[p] <= 1.0e-4f) open.emplace(length[p] = 0.0f, p);
        }
        if (open.empty()) return;
        const auto spread = [&] {
            while (!open.empty()) {
                const auto [so, p] = open.top();
                open.pop();
                if (so > length[p]) continue;
                for (const auto &[next, rest] : beside[p])
                    if (so + rest < length[next]) {
                        holder[next] = holder[p];
                        open.emplace(length[next] = so + rest, next);
                    }
            }
        };
        spread();
        std::vector<uint32_t> piece;
        for (uint32_t first = 0; first < count; ++first) {
            if (length[first] < far) continue;
            piece.assign(1, first);
            std::unordered_set<uint32_t> in{first};
            for (std::size_t i = 0; i < piece.size(); ++i)
                for (const auto &[next, rest] : beside[piece[i]])
                    if (in.insert(next).second) piece.push_back(next);
            struct Tie { float distance; uint32_t from, to; };
            std::vector<Tie> ties;
            for (const uint32_t p : piece) {
                Tie tie{far, p, p};
                for (uint32_t q = 0; q < count; ++q)
                    if (length[q] < far)
                        if (const float d = glm::distance(at(p), at(q)); d < tie.distance) tie = {d, p, q};
                ties.push_back(tie);
            }
            const std::size_t kept = std::min<std::size_t>(3, ties.size());
            std::partial_sort(ties.begin(), ties.begin() + static_cast<std::ptrdiff_t>(kept), ties.end(),
                              [](const Tie &a, const Tie &b) { return a.distance < b.distance; });
            for (std::size_t i = 0; i < kept; ++i) {
                const Tie &tie = ties[i];
                edges.push_back({tie.from, tie.to, tie.distance, maxDistance[tie.to] > 1.0e-4f ? 0.5f : 1.0f});
                beside[tie.from].emplace_back(tie.to, tie.distance);
                beside[tie.to].emplace_back(tie.from, tie.distance);
                if (const float so = length[tie.to] + tie.distance; so < length[tie.from]) {
                    holder[tie.from] = holder[tie.to];
                    open.emplace(length[tie.from] = so, tie.from);
                }
            }
            spread();
        }
    }

    void MeshPartInstance::setClothFloor(const glm::vec3 &point, const glm::vec3 &normal) {
        const float length = glm::length(normal);
        if (!std::isfinite(glm::dot(point, point)) || !std::isfinite(length) || length < 1.0e-6f)
            throw std::invalid_argument("SetClothFloor needs a finite point and a normal");
        if (cloth_) cloth_->floor = glm::vec4{normal / length, glm::dot(normal / length, point)};
    }

    void MeshPartInstance::clearClothFloor() noexcept {
        if (cloth_) cloth_->floor.reset();
    }

    void MeshPartInstance::prepareCloth() {
        if (!cloth_ || !skin_) return;
        Cloth &c = *cloth_;
        MeshPartInstance *body = c.settings.bodyMargin > 0.0f ? wornOn_ : nullptr;
        if (body == nullptr || !body->skin_) {
            c.bones.clear();
            c.bonesOf.reset();
            return;
        }
        // Once for a body: a face that moves changes its skin, not what hair lies on.
        const std::shared_ptr<const SkinnedMeshSource> &made = body->unmorphed_ ? body->unmorphed_ : body->skin_;
        if (c.bonesOf != made || c.bonesSize != body->size()) {
            c.bonesOf = made;
            c.bonesSize = body->size();
            c.bonesPlaced = false;
            c.bones.clear();
            // The joints its held points are on.
            std::unordered_set<std::string> own;
            for (std::size_t p = 0; p < c.seed.size(); ++p) {
                if (c.maxDistance[p] > 1.0e-4f) continue;
                const types::SkinVertex &influence = skin_->influences[c.seed[p]];
                for (int slot = 0; slot < 4; ++slot)
                    if (influence.weights[slot] > 0.5f) own.emplace(skin_->skeleton->jointName(influence.joints[slot]));
            }
            // Every point of the skin is in the hull of the bone that moves it
            // most, so that none lies between two of them.
            const SkinnedMeshSource &worn = *body->skin_;
            const glm::vec3 size = body->size();
            std::vector<std::vector<glm::vec3>> points(worn.skeleton->jointCount());
            for (std::size_t i = 0; i < std::min(worn.vertices.size(), worn.influences.size()); ++i) {
                const types::SkinVertex &influence = worn.influences[i];
                int most = 0;
                for (int slot = 1; slot < 4; ++slot)
                    if (influence.weights[slot] > influence.weights[most]) most = slot;
                if (influence.joints[most] < points.size()) points[influence.joints[most]].push_back(worn.vertices[i].position);
            }
            const auto toBone = [&](const uint32_t joint, const glm::vec3 &at) {
                return glm::vec3{worn.skeleton->inverseBind(joint) * glm::vec4{at, 1.0f}} * size;
            };
            const auto outside = [](const Cloth::Bone &bone, const glm::vec3 &x) {
                float most = -std::numeric_limits<float>::max();
                for (const glm::vec4 &plane : bone.planes) most = std::max(most, glm::dot(glm::vec3{plane}, x) - plane.w);
                return most;
            };
            for (uint32_t joint = 0; joint < points.size(); ++joint) {
                if (points[joint].size() < 4) continue;
                Cloth::Bone bone{.joint = joint, .radius = 0.0f, .middle = glm::vec3{0.0f}, .planes = {}, .open = ~0u};
                glm::vec3 low{std::numeric_limits<float>::max()}, high{std::numeric_limits<float>::lowest()};
                for (const glm::vec3 &point : points[joint]) {
                    low = glm::min(low, toBone(joint, point));
                    high = glm::max(high, toBone(joint, point));
                }
                bone.middle = (low + high) * 0.5f;
                for (const glm::vec3 &point : points[joint]) bone.radius = std::max(bone.radius, glm::distance(toBone(joint, point), bone.middle));
                // Not a finger: they are many, and thinner than what would lie on them.
                if (bone.radius < 0.04f * size.y) continue;
                // The 26 directions of a cube's faces, edges and corners.
                for (int x = -1; x <= 1; ++x)
                    for (int y = -1; y <= 1; ++y)
                        for (int z = -1; z <= 1; ++z) {
                            if (x == 0 && y == 0 && z == 0) continue;
                            const glm::vec3 way = glm::normalize(glm::vec3{float(x), float(y), float(z)});
                            float most = -std::numeric_limits<float>::max();
                            for (const glm::vec3 &point : points[joint]) most = std::max(most, glm::dot(toBone(joint, point), way));
                            bone.planes.emplace_back(way, most);
                        }
                if (own.contains(std::string{worn.skeleton->jointName(joint)}))
                    for (const uint32_t vertex : c.seed)
                        bone.made.push_back(std::min(outside(bone, toBone(joint, skin_->vertices[vertex].position)) - c.settings.bodyMargin, 0.0f));
                c.bones.push_back(std::move(bone));
            }
            // Just past a face, as the body was made: inside another bone, it is no way out.
            for (Cloth::Bone &bone : c.bones) {
                glm::vec3 middle{0.0f};
                for (const glm::vec3 &point : points[bone.joint]) middle += toBone(bone.joint, point);
                middle /= static_cast<float>(points[bone.joint].size());
                const glm::mat4 back = glm::inverse(worn.skeleton->inverseBind(bone.joint));
                for (std::size_t i = 0; i < bone.planes.size(); ++i) {
                    const glm::vec3 way{bone.planes[i]};
                    const glm::vec3 past = middle + way * (bone.planes[i].w - glm::dot(way, middle) + 0.01f);
                    const glm::vec3 bind{back * glm::vec4{past / size, 1.0f}};
                    for (const Cloth::Bone &other : c.bones)
                        if (&other != &bone && outside(other, toBone(other.joint, bind)) < 0.0f) bone.open &= ~(1u << i);
                }
                if (bone.open == 0) bone.open = ~0u;
            }
        }
        for (Cloth::Bone &bone : c.bones) {
            const PFrame frame = body->jointWorldPFrame(bone.joint);
            bone.position = frame.position;
            bone.rotation = frame.rotation;
            if (!c.bonesPlaced) {
                bone.before = bone.position;
                bone.rotationBefore = bone.rotation;
            }
        }
        c.bonesPlaced = true;
    }

    void MeshPartInstance::resetCloth() {
        if (cloth_) cloth_->primed = false;
    }

    void MeshPartInstance::applyCloth() {
        Cloth &c = *cloth_;
        if (c.base.size() != deformed_.size()) return;
        for (std::size_t i = 0; i < deformed_.size(); ++i)
            deformed_[i].position = c.base[i] + c.offset[c.particleOf[i]];
    }

    void MeshPartInstance::stepCloth(float dt) {
        if (!cloth_ || !skin_) return;
        updateSkinning();
        Cloth &c = *cloth_;
        if (c.base.size() != deformed_.size()) return;
        const ClothSettings &k = c.settings;
        const PFrame frame = worldPFrame();
        const glm::vec3 sz = size();
        const float scale = (sz.x + sz.y + sz.z) / 3.0f;
        const glm::quat toLocal = glm::conjugate(glm::normalize(frame.rotation));
        const std::size_t count = c.seed.size();

        // This frame's skinned targets and outward normals, in the World.
        std::vector<glm::vec3> &goal = c.goal;
        std::fill(c.normal.begin(), c.normal.end(), glm::vec3{0.0f});
        for (std::size_t p = 0; p < count; ++p) goal[p] = frame.transformPoint(c.base[c.seed[p]] * sz);
        for (std::size_t i = 0; i < deformed_.size(); ++i)
            if (c.seed[c.particleOf[i]] == i || skin_->vertices[i].uv1.y > 0.5f)
                c.normal[c.particleOf[i]] += deformed_[i].normal;
        for (auto &n : c.normal) {
            const float length = glm::length(n);
            n = length > 1.0e-8f ? frame.rotation * (n / length) : glm::vec3{0.0f};
        }

        const bool teleported = glm::length(frame.position - c.origin) > 2.0f;
        c.origin = frame.position;
        if (!c.primed || teleported) {
            c.position = goal;
            c.previous = goal;
            c.target = goal;
            std::fill(c.offset.begin(), c.offset.end(), glm::vec3{0.0f});
            c.primed = true;
            c.bonesPlaced = false;
            applyCloth();
            return;
        }

        const auto limit = [&](const std::size_t p, const std::vector<glm::vec3> &goals) {
            const glm::vec3 &at = goals[p];
            const float reach = c.maxDistance[p] * k.maxDistanceScale * scale;
            glm::vec3 &x = c.position[p];
            if (reach <= 1.0e-5f) { x = at; return; }
            // Backstop: never inside the skinned surface (the body is under it).
            const glm::vec3 n = c.normal[p] * k.backstop;
            const float inward = std::min(0.004f * scale, reach * 0.3f);
            const float depth = glm::dot(x - at, n);
            if (depth < -inward) x -= n * (depth + inward);
            const glm::vec3 d = x - at;
            const float distance2 = glm::dot(d, d);
            if (distance2 > reach * reach)
                x = at + d * (reach * glm::inversesqrt(distance2));
            if (k.strands && c.holder[p] != p) {
                const glm::vec3 &from = goals[c.holder[p]];
                const glm::vec3 out = x - from;
                const float length = c.length[p] * scale, so2 = glm::dot(out, out);
                if (so2 > length * length) x = from + out * (length * glm::inversesqrt(so2));
            }
        };

        // The bones it may meet in this step: any that comes near where it is.
        c.near.clear();
        if (!c.bones.empty()) {
            glm::vec3 low{std::numeric_limits<float>::max()}, high{std::numeric_limits<float>::lowest()};
            for (std::size_t p = 0; p < count; ++p) {
                low = glm::min(low, glm::min(c.position[p], goal[p]));
                high = glm::max(high, glm::max(c.position[p], goal[p]));
            }
            for (uint32_t i = 0; i < c.bones.size(); ++i) {
                const Cloth::Bone &bone = c.bones[i];
                const glm::vec3 middle = bone.position + bone.rotation * bone.middle;
                const glm::vec3 away = middle - glm::clamp(middle, low, high);
                const float reach = bone.radius + k.bodyMargin + glm::distance(bone.position, bone.before) + 0.05f;
                if (glm::dot(away, away) < reach * reach) c.near.push_back(i);
            }
            // A bit each in `meets`: were there more, those nearest to its middle.
            if (c.near.size() > 32) {
                const glm::vec3 middle = (low + high) * 0.5f;
                const auto so = [&](const uint32_t i) { return glm::distance(c.bones[i].position, middle) - c.bones[i].radius; };
                std::ranges::nth_element(c.near, c.near.begin() + 32, {}, so);
                c.near.resize(32);
            }
        }
        // They move along with the substeps, or a fast turn would jump past it.
        const auto bonesAt = [&](const float t) {
            for (const uint32_t i : c.near) {
                Cloth::Bone &bone = c.bones[i];
                bone.at = glm::mix(bone.before, bone.position, t);
                const float same = glm::dot(bone.rotationBefore, bone.rotation) < 0.0f ? -1.0f : 1.0f;
                bone.turned = glm::normalize(bone.rotationBefore * (1.0f - t) + bone.rotation * (same * t));
            }
            // Which each point could touch, once for all the passes over it.
            c.meets.assign(count, 0u);
            for (std::size_t n = 0; n < c.near.size(); ++n) {
                const Cloth::Bone &bone = c.bones[c.near[n]];
                const glm::vec3 middle = bone.at + bone.turned * bone.middle;
                const float reach = bone.radius + k.bodyMargin + 0.03f;
                for (std::size_t p = 0; p < count; ++p) {
                    const glm::vec3 from = c.position[p] - middle;
                    c.meets[p] |= static_cast<uint32_t>(glm::dot(from, from) < reach * reach) << n;
                }
            }
        };
        // Out of the body and up from the ground. What that moves it by is no
        // speed, and what it touches slows it.
        const auto pushOut = [&](const std::size_t p) {
            if (c.maxDistance[p] <= 1.0e-4f) return;
            glm::vec3 &x = c.position[p];
            glm::vec3 &prev = c.previous[p];
            for (uint32_t left = c.meets[p]; left != 0; left &= left - 1) {
                const Cloth::Bone &bone = c.bones[c.near[static_cast<std::size_t>(std::countr_zero(left))]];
                const glm::vec3 local = glm::conjugate(bone.turned) * (x - bone.at);
                const float allowed = bone.made.empty() ? 0.0f : bone.made[p];
                float outside = -std::numeric_limits<float>::max();
                glm::vec3 way{0.0f};
                bool inside = true;
                for (std::size_t face = 0; face < bone.planes.size() && inside; ++face) {
                    const glm::vec4 &plane = bone.planes[face];
                    const float so = glm::dot(glm::vec3{plane}, local) - plane.w - k.bodyMargin;
                    inside = so < allowed;
                    if (so <= outside || (bone.open >> face & 1u) == 0) continue;
                    outside = so;
                    way = glm::vec3{plane};
                }
                if (!inside) continue;
                const glm::vec3 push = bone.turned * way * (allowed - outside);
                x += push;
                prev += push;
                prev = glm::mix(prev, x, 0.1f);
            }
            if (c.floor) {
                const glm::vec3 up{*c.floor};
                const float above = glm::dot(up, x) - c.floor->w - k.bodyMargin;
                if (above < 0.0f) {
                    x -= up * above;
                    prev -= up * above;
                    prev = glm::mix(prev, x, 0.4f);
                }
            }
        };

        // 1 where a strand is held close, less the freer it is.
        const auto nearHead = [&](const std::size_t p) { return std::min(1.0f, 0.05f / (c.maxDistance[p] * k.maxDistanceScale + 1.0e-6f)); };

        // Gravity, less the gravity the garment's drape already holds: the
        // mesh hangs as it did on the upright body, so only a change of
        // pose (a lean, lying on the ground) adds sag. Per particle, the
        // baked "down" turns with the bones its vertex follows.
        std::vector<glm::vec3> &fall = c.fall;
        std::fill(fall.begin(), fall.end(), glm::vec3{0.0f});
        if (k.gravity != 0.0f) {
            const glm::vec3 down{0.0f, -1.0f, 0.0f};
            for (std::size_t p = 0; p < count; ++p) {
                if (c.maxDistance[p] <= 1.0e-4f) continue;
                const types::SkinVertex &influence = skin_->influences[c.seed[p]];
                // Gravity uses only the negative Y column of the blend.
                glm::vec3 column{0.0f};
                for (int slot = 0; slot < 4; ++slot)
                    if (influence.weights[slot] > 0.0f && influence.joints[slot] < skinMatrices_.size())
                        column += glm::vec3{skinMatrices_[influence.joints[slot]][1]} * influence.weights[slot];
                const glm::vec3 baked = -column;
                const float length = glm::length(baked);
                const glm::vec3 bakedWorld = length > 1.0e-6f ? frame.rotation * (baked / length) : down;
                // Hair weighs all it does but where it is held: what a shoulder has
                // moved aside hangs from there.
                fall[p] = (down - bakedWorld * (k.strands ? nearHead(p) : 1.0f)) * k.gravity;
            }
        }

        dt = std::min(std::max(dt, 0.0f), 1.0f / 20.0f);
        if (dt > 0.0f) {
            // 60 Hz substeps: position-based constraints stay stable at
            // that rate, and a slow frame costs at most three.
            const int substeps = std::clamp(static_cast<int>(std::ceil(dt * 60.0f - 0.01f)), 1, 3);
            const float h = dt / static_cast<float>(substeps);
            const float keep = std::pow(1.0f - k.damping, h * 60.0f);
            const float pull = 1.0f - std::pow(1.0f - k.shape, h * 60.0f);
            c.substepGoal.resize(count);
            for (int s = 1; s <= substeps; ++s) {
                const float t0 = static_cast<float>(s - 1) / substeps, t1 = static_cast<float>(s) / substeps;
                for (std::size_t p = 0; p < count; ++p) {
                    const glm::vec3 from = glm::mix(c.target[p], goal[p], t0), to = glm::mix(c.target[p], goal[p], t1);
                    c.substepGoal[p] = to;
                    if (c.maxDistance[p] <= 1.0e-4f) { c.position[p] = c.previous[p] = to; continue; }
                    // Part of the body's motion carries the cloth with it;
                    // the rest it must catch up with (inertia).
                    const glm::vec3 carry = (to - from) * (1.0f - k.inertia);
                    glm::vec3 &x = c.position[p];
                    glm::vec3 &prev = c.previous[p];
                    x += carry;
                    prev += carry;
                    const glm::vec3 velocity = (x - prev) * keep;
                    prev = x;
                    x += velocity + fall[p] * (h * h);
                    // Hair keeps its cut near the head; further down it only hangs.
                    const float held = k.strands ? nearHead(p) : 1.0f;
                    x += (to - x) * (pull * held * held);
                }
                bonesAt(t1);
                for (int iteration = 0; iteration < k.iterations; ++iteration) {
                    for (const auto &edge : c.edges) {
                        glm::vec3 &xa = c.position[edge.a];
                        glm::vec3 &xb = c.position[edge.b];
                        const glm::vec3 d = xb - xa;
                        const float length2 = glm::dot(d, d);
                        if (length2 < 1.0e-18f) continue;
                        const float rest = edge.rest * scale;
                        const float strain = 1.0f - rest * glm::inversesqrt(length2);
                        const float stiffness = strain < 0.0f ? k.compression : k.stretch;
                        const glm::vec3 correction = d * (strain * stiffness);
                        xa += correction * edge.shareA;
                        xb -= correction * (1.0f - edge.shareA);
                    }
                    for (std::size_t p = 0; p < count; ++p) limit(p, c.substepGoal);
                    // The last passes settle it against what it lies on.
                    if ((!c.near.empty() || c.floor) && iteration + 3 > k.iterations)
                        for (std::size_t p = 0; p < count; ++p) pushOut(p);
                }
            }
        } else {
            // Paused, it still stays out of what it was pushed out of.
            bonesAt(1.0f);
            for (std::size_t p = 0; p < count; ++p) {
                // Being put right is no speed it goes on with afterwards.
                const glm::vec3 speed = c.position[p] - c.previous[p];
                limit(p, goal);
                pushOut(p);
                c.previous[p] = c.position[p] - speed;
            }
        }
        c.target = goal;
        for (Cloth::Bone &bone : c.bones) {
            bone.before = bone.position;
            bone.rotationBefore = bone.rotation;
        }
        float sum = 0.0f, largest = 0.0f;
        std::size_t free = 0;
        for (std::size_t p = 0; p < count; ++p) {
            const glm::vec3 d = c.position[p] - goal[p];
            c.offset[p] = (toLocal * d) / sz;
            if (c.maxDistance[p] <= 1.0e-4f) continue;
            const float length = glm::length(d);
            sum += length;
            largest = std::max(largest, length);
            ++free;
        }
        c.motion = {free ? sum / static_cast<float>(free) : 0.0f, largest};
        applyCloth();
    }

    LocalBounds MeshPartInstance::localBounds() const {
        if (skinsOnGpu()) const_cast<MeshPartInstance *>(this)->updateSkinning();
        if (skin_ && !deformed_.empty()) {
            LocalBounds bounds{glm::vec3{std::numeric_limits<float>::max()},
                               glm::vec3{std::numeric_limits<float>::lowest()}};
            for (const types::Vertex &vertex : deformed_) {
                bounds.min = glm::min(bounds.min, vertex.position);
                bounds.max = glm::max(bounds.max, vertex.position);
            }
            return {bounds.min * size(), bounds.max * size()};
        }
        if (meshBounds_)
            return {meshBounds_->min * size(), meshBounds_->max * size()};
        return BasePart::localBounds();
    }

    render::RenderItem MeshPartInstance::visualTransform() const {
        render::RenderItem item = BasePart::visualTransform();
        if (skinsOnGpu() && bind_ != nullptr) {
            item.skin = bind_;
            item.skinMatrices = skinMatrices_;
            item.skinBounds = skinBounds_;
        } else if (skin_) {
            item.deformedVertices = deformed_;
        }
        // Impacts are attached per frame (VisualScene::takeStains), never
        // here: this item is cached between frames.
        item.stainSurface = stainSurface_;
        item.stainResolution = stainResolution();
        item.stainAbsorbency = stainAbsorbency();
        item.wounds = wounds_;
        return item;
    }
}
