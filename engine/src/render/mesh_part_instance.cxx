#include "engine/render/mesh_part_instance.hxx"

#include <algorithm>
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
        glm::vec3 origin{0.0f};
        glm::vec2 motion{0.0f};
        bool primed{false};
    };

    MeshPartInstance::~MeshPartInstance() = default;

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
        if (skin_) {
            hiddenCount_.assign(skin_->vertices.size(), 0);
            pose_ = skin_->skeleton->restPose();
            modelMatrices_.resize(pose_.size());
            skinMatrices_.resize(pose_.size());
            matricesDirty_ = true;
            poseDirty_ = true;
            updateSkinning();
        } else {
            poseDirty_ = false;
            matricesDirty_ = false;
        }
        SkinChanged.fire();
        VisualChanged.fire();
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
        poseDirty_ = true;
        matricesDirty_ = true;
    }

    void MeshPartInstance::resetPose() {
        if (!skin_)
            return;
        pose_ = skin_->skeleton->restPose();
        poseDirty_ = true;
        matricesDirty_ = true;
    }

    void MeshPartInstance::updateModelMatrices() {
        if (!matricesDirty_ || !skin_)
            return;
        skin_->skeleton->modelMatrices(pose_, modelMatrices_);
        matricesDirty_ = false;
    }

    glm::mat4 MeshPartInstance::jointModelMatrix(const uint32_t joint) {
        if (joint >= pose_.size())
            throw std::out_of_range("joint index is outside this MeshPart's skeleton");
        updateModelMatrices();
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

    void MeshPartInstance::updateSkinning() {
        if (!poseDirty_ || !skin_)
            return;
        updateModelMatrices();
        skin_->skeleton->skinMatrices(modelMatrices_, skinMatrices_);
        const auto *before = deformed_.data();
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
                                 const float amount, const float wetness) {
        const auto finite = [](const glm::vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); };
        if (!finite(worldPoint) || !std::isfinite(radius) || radius <= 0.0f)
            throw std::invalid_argument("a stain needs a finite point and a positive radius");
        if (!finite(color) || glm::any(glm::lessThan(color, glm::vec3{0.0f})) ||
            glm::any(glm::greaterThan(color, glm::vec3{1.0f})))
            throw std::invalid_argument("stain colour components must be between 0 and 1");
        if (!std::isfinite(amount) || amount < 0.0f || amount > 1.0f ||
            !std::isfinite(wetness) || wetness < 0.0f || wetness > 1.0f)
            throw std::invalid_argument("stain amount and wetness must be between 0 and 1");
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
                                  .amount = amount, .wetness = wetness});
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
                    poseDirty_ = true;
                }
                return;
            }
        }
        handCurls_.push_back({*joint, amount, direction});
        curlsDirty_ = true;
        poseDirty_ = true;
    }

    glm::vec4 MeshPartInstance::vertexColor(const std::size_t index) const {
        glm::vec4 color{1.0f};
        // A negative alpha is the hidden-skin flag standard.frag discards on
        // (vertex colours are float; real vertex alpha is never negative).
        if (index < hiddenCount_.size() && hiddenCount_[index] > 0) color.a = -1.0f;
        return color;
    }

    void MeshPartInstance::refreshColors() {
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
        cloth_ = std::move(cloth);
        setClothSettings(settings);
        poseDirty_ = true;
        updateSkinning();
        // The default StainAbsorbency follows whether the part is cloth.
        if (!stainAbsorbency_) VisualChanged.fire();
        return true;
    }

    void MeshPartInstance::disableCloth() {
        if (!cloth_) return;
        cloth_.reset();
        poseDirty_ = true;
        if (!stainAbsorbency_) VisualChanged.fire();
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
            !in(settings.stretch, 0.0f, 1.0f) || !in(settings.compression, 0.0f, 1.0f) || settings.iterations < 1 || settings.iterations > 16)
            throw std::invalid_argument("invalid cloth settings");
        if (cloth_) cloth_->settings = settings;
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
            applyCloth();
            return;
        }

        const auto limit = [&](const std::size_t p, const glm::vec3 &at) {
            const float reach = c.maxDistance[p] * k.maxDistanceScale * scale;
            glm::vec3 &x = c.position[p];
            if (reach <= 1.0e-5f) { x = at; return; }
            // Backstop: never inside the skinned surface (the body is under it).
            const glm::vec3 n = c.normal[p];
            const float inward = std::min(0.004f * scale, reach * 0.3f);
            const float depth = glm::dot(x - at, n);
            if (depth < -inward) x -= n * (depth + inward);
            const glm::vec3 d = x - at;
            const float distance2 = glm::dot(d, d);
            if (distance2 > reach * reach)
                x = at + d * (reach * glm::inversesqrt(distance2));
        };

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
                fall[p] = (down - bakedWorld) * k.gravity;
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
                    x += (to - x) * pull;
                }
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
                    for (std::size_t p = 0; p < count; ++p) limit(p, c.substepGoal[p]);
                }
            }
        } else {
            for (std::size_t p = 0; p < count; ++p) limit(p, goal[p]);
        }
        c.target = goal;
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
        if (skin_)
            item.deformedVertices = deformed_;
        // Impacts are attached per frame (VisualScene::takeStains), never
        // here: this item is cached between frames.
        item.stainSurface = stainSurface_;
        item.stainResolution = stainResolution();
        item.stainAbsorbency = stainAbsorbency();
        return item;
    }
}
