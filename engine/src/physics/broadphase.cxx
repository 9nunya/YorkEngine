#include "engine/physics/detail/collision.hxx"

#include <algorithm>
#include <cmath>
#include <limits>
#include <type_traits>

#if defined(YORK_PHYSICS_SIMD) && (defined(__ARM_NEON) || defined(__ARM_NEON__) || defined(_M_ARM64))
#include <arm_neon.h>
#define YORK_PHYSICS_NEON 1
#elif defined(YORK_PHYSICS_SIMD) && (defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2))
#include <emmintrin.h>
#define YORK_PHYSICS_SSE2 1
#endif

namespace york::engine::physics::detail {
    Aabb bounds(const Collider &collider, const PFrame &bodyPose) {
        const PFrame pose = compose(bodyPose, collider.localPose);
        return std::visit([&](const auto &shape) -> Aabb {
            using Shape = std::decay_t<decltype(shape)>;
            if constexpr (std::is_same_v<Shape, Shapes::Sphere>) {
                const glm::vec3 extent{shape.radius};
                return {pose.position - extent, pose.position + extent};
            } else if constexpr (std::is_same_v<Shape, Shapes::Box>) {
                const glm::mat3 axes = glm::mat3_cast(pose.rotation);
                const glm::vec3 halfSize{shape.length * 0.5f, shape.height * 0.5f,
                                         shape.width * 0.5f};
                const glm::vec3 extent = glm::abs(axes[0]) * halfSize.x +
                                         glm::abs(axes[1]) * halfSize.y +
                                         glm::abs(axes[2]) * halfSize.z;
                return {pose.position - extent, pose.position + extent};
            } else if constexpr (std::is_same_v<Shape, Shapes::Capsule>) {
                const glm::vec3 axis = pose.rotation * glm::vec3{0.0f, shape.height * 0.5f, 0.0f};
                const glm::vec3 extent{shape.radius};
                return {glm::min(pose.position - axis, pose.position + axis) - extent,
                        glm::max(pose.position - axis, pose.position + axis) + extent};
            } else {
                glm::vec3 minimum{std::numeric_limits<float>::max()};
                glm::vec3 maximum{-std::numeric_limits<float>::max()};
                for (const glm::vec3 point : shape.points) {
                    const glm::vec3 worldPoint = pose.transformPoint(point);
                    minimum = glm::min(minimum, worldPoint);
                    maximum = glm::max(maximum, worldPoint);
                }
                return {minimum, maximum};
            }
        }, collider.geometry);
    }

    namespace {
        Aabb boxUnion(const Aabb &a, const Aabb &b) {
            return {glm::min(a.minimum, b.minimum), glm::max(a.maximum, b.maximum)};
        }

        Aabb combine(std::span<const Aabb> boxes) {
            Aabb combined = boxes.front();
            for (const Aabb &box : boxes.subspan(1))
                combined = boxUnion(combined, box);
            return combined;
        }
    }

    void StaticBroadphase::refresh(std::span<RigidBody *const> bodies,
                                  std::span<const std::span<const Aabb>> colliderBounds) {
        // Dynamic-heavy scenes retain the existing SIMD sweep. Count enough
        // statics to decide before copying or combining any collider bounds.
        const std::size_t fixedCount = static_cast<std::size_t>(std::count_if(bodies.begin(), bodies.end(),
            [](const RigidBody *body) { return body->mode == BodyMode::Static && !body->colliders.empty(); }));
        if (fixedCount <= 64 || fixedCount <= bodies.size() / 2) {
            nodes_.clear();
            fixed_.clear();
            return;
        }
        bool changed = fixed_.size() != fixedCount;
        snapshot_.clear();
        snapshot_.reserve(fixedCount);
        moving_.clear();
        for (std::size_t i = 0; i < bodies.size(); ++i) {
            const auto boxes = colliderBounds[i];
            if (boxes.empty()) continue;
            if (bodies[i]->mode != BodyMode::Static) {
                moving_.push_back({{}, i});
                continue;
            }
            const auto box = combine(boxes);
            if (!changed) {
                const auto &old = fixed_[snapshot_.size()];
                changed = old.index != i || old.box.minimum != box.minimum || old.box.maximum != box.maximum;
            }
            snapshot_.push_back({box, i});
        }
        if (!changed) return;
        fixed_.swap(snapshot_);
        partitions_ = fixed_;
        nodes_.clear();
        nodes_.reserve(partitions_.size());
        build(0, partitions_.size());
    }

    std::size_t StaticBroadphase::build(std::size_t begin, std::size_t end) {
        Aabb box = partitions_[begin].box;
        for (std::size_t i = begin + 1; i < end; ++i)
            box = boxUnion(box, partitions_[i].box);
        const auto index = nodes_.size();
        nodes_.push_back({box, begin, end});
        if (end - begin > 8) {
            const glm::vec3 extent = box.maximum - box.minimum;
            const int axis = extent.x >= extent.y && extent.x >= extent.z ? 0 : extent.y >= extent.z ? 1 : 2;
            const auto mid = begin + (end - begin) / 2;
            std::nth_element(partitions_.begin() + begin, partitions_.begin() + mid, partitions_.begin() + end,
                [axis](const Proxy &a, const Proxy &b) {
                    const double x = static_cast<double>(a.box.minimum[axis]) + a.box.maximum[axis];
                    const double y = static_cast<double>(b.box.minimum[axis]) + b.box.maximum[axis];
                    return x == y ? a.index < b.index : x < y;
                });
            const auto left = build(begin, mid);
            const auto right = build(mid, end);
            nodes_[index].left = left;
            nodes_[index].right = right;
        }
        return index;
    }

    void StaticBroadphase::query(std::size_t index, const Proxy &moving,
                                  std::vector<std::pair<std::size_t, std::size_t>> &out) const {
        const auto &node = nodes_[index];
        if (!overlaps(node.box, moving.box)) return;
        if (node.left != 0) {
            query(node.left, moving, out);
            query(node.right, moving, out);
            return;
        }
        for (std::size_t i = node.begin; i < node.end; ++i) {
            const auto &fixed = partitions_[i];
            if (overlaps(fixed.box, moving.box))
                out.emplace_back(std::min(fixed.index, moving.index), std::max(fixed.index, moving.index));
        }
    }

    std::vector<std::pair<std::size_t, std::size_t>>
    StaticBroadphase::pairs(std::span<const std::span<const Aabb>> colliderBounds) {
        std::vector<std::pair<std::size_t, std::size_t>> out;
        for (auto &proxy : moving_)
            proxy.box = combine(colliderBounds[proxy.index]);
        std::sort(moving_.begin(), moving_.end(), [](const Proxy &a, const Proxy &b) {
            return a.box.minimum.x == b.box.minimum.x ? a.index < b.index :
                   a.box.minimum.x < b.box.minimum.x;
        });
        for (std::size_t i = 0; i < moving_.size(); ++i) {
            const auto &a = moving_[i];
            query(0, a, out);
            for (std::size_t j = i + 1; j < moving_.size(); ++j) {
                const auto &b = moving_[j];
                if (b.box.minimum.x > a.box.maximum.x) break;
                if (overlaps(a.box, b.box))
                    out.emplace_back(std::min(a.index, b.index), std::max(a.index, b.index));
            }
        }
        std::sort(out.begin(), out.end());
        return out;
    }

    bool simdBroadphaseAvailable() noexcept {
#if defined(YORK_PHYSICS_NEON) || defined(YORK_PHYSICS_SSE2)
        return true;
#else
        return false;
#endif
    }

    std::vector<std::pair<std::size_t, std::size_t>> candidatePairs(const std::vector<RigidBody *> &bodies,
                                                                    bool useSimd, bool includeStaticPairs,
                                                                    std::span<const std::span<const Aabb>> colliderBounds) {
        // `fixed`: a Static body. Two of those never need a contact, and a
        // world full of static props (rocks, tree limbs that overlap their own
        // tree) would otherwise emit a huge pair list every tick only to drop
        // it again, so static-static pairs are never emitted at all.
        struct Proxy { Aabb bounds; std::size_t index; bool fixed; };
        std::vector<Proxy> proxies;
        proxies.reserve(bodies.size());
        for (std::size_t index = 0; index < bodies.size(); ++index) {
            const RigidBody &body = *bodies[index];
            if (body.colliders.empty())
                continue;
            const auto box = [&](std::size_t child) {
                return colliderBounds.empty() ? bounds(body.colliders[child], body.worldPose)
                                              : colliderBounds[index][child];
            };
            Aabb combined = box(0);
            for (std::size_t child = 1; child < body.colliders.size(); ++child) {
                const Aabb next = box(child);
                combined.minimum = glm::min(combined.minimum, next.minimum);
                combined.maximum = glm::max(combined.maximum, next.maximum);
            }
            proxies.push_back({combined, index, !includeStaticPairs && body.mode == BodyMode::Static});
        }
        const auto staticCount = static_cast<std::size_t>(
            std::count_if(proxies.begin(), proxies.end(), [](const Proxy &proxy) { return proxy.fixed; }));
        // Only when statics dominate: an all-dynamic pile is faster through the
        // SIMD full sweep below.
        if (!includeStaticPairs && staticCount > 64 && staticCount * 2 > proxies.size()) {
            // Split sweep. Worlds here are a few hundred moving bodies among
            // thousands of statics (props, tree limbs). Sorting and sweeping
            // all of them every substep cost more than the solver; instead
            // sort only the moving ones, sweep those against each other, and
            // look each static up in that sorted list by a binary search on
            // min.x. Same overlap test, same pair set, same final sort: the
            // result is identical to the full sweep.
            std::vector<Proxy> moving;
            std::vector<Proxy> statics;
            moving.reserve(proxies.size());
            for (const Proxy &proxy : proxies)
                (proxy.fixed ? statics : moving).push_back(proxy);
            std::sort(moving.begin(), moving.end(), [](const Proxy &a, const Proxy &b) {
                return a.bounds.minimum.x == b.bounds.minimum.x ? a.index < b.index :
                       a.bounds.minimum.x < b.bounds.minimum.x;
            });
            float widest = 0.0f;
            for (const Proxy &proxy : moving)
                widest = std::max(widest, proxy.bounds.maximum.x - proxy.bounds.minimum.x);
            std::vector<std::pair<std::size_t, std::size_t>> candidates;
            const auto emit = [&](const Proxy &a, const Proxy &b) {
                candidates.emplace_back(std::min(a.index, b.index), std::max(a.index, b.index));
            };
            for (std::size_t first = 0; first < moving.size(); ++first)
                for (std::size_t second = first + 1; second < moving.size(); ++second) {
                    if (moving[second].bounds.minimum.x > moving[first].bounds.maximum.x)
                        break;
                    if (overlaps(moving[first].bounds, moving[second].bounds))
                        emit(moving[first], moving[second]);
                }
            if (!moving.empty()) {
                for (const Proxy &fixed : statics) {
                    // Any moving box starting left of this is at most `widest`
                    // wide; the slack covers float rounding in min + width.
                    const float from = fixed.bounds.minimum.x - widest -
                                       1.0e-4f * (1.0f + std::abs(fixed.bounds.minimum.x) + widest);
                    auto it = std::lower_bound(moving.begin(), moving.end(), from,
                        [](const Proxy &proxy, const float x) { return proxy.bounds.minimum.x < x; });
                    for (; it != moving.end() && it->bounds.minimum.x <= fixed.bounds.maximum.x; ++it)
                        if (overlaps(it->bounds, fixed.bounds))
                            emit(*it, fixed);
                }
            }
            std::sort(candidates.begin(), candidates.end());
            return candidates;
        }
        std::sort(proxies.begin(), proxies.end(), [](const Proxy &a, const Proxy &b) {
            return a.bounds.minimum.x == b.bounds.minimum.x ? a.index < b.index :
                   a.bounds.minimum.x < b.bounds.minimum.x;
        });
        std::vector<std::pair<std::size_t, std::size_t>> candidates;
        for (std::size_t first = 0; first < proxies.size(); ++first) {
            std::size_t second = first + 1;
            const bool fixedFirst = proxies[first].fixed;
#if defined(YORK_PHYSICS_NEON)
            if (useSimd) {
                // Compare four independent AABBs per lane. Preserve scalar pair order.
                for (; second + 4 <= proxies.size() &&
                       proxies[second + 3].bounds.minimum.x <= proxies[first].bounds.maximum.x; second += 4) {
                    float minY[4], maxY[4], minZ[4], maxZ[4];
                    for (int lane = 0; lane < 4; ++lane) {
                        const Aabb &box = proxies[second + lane].bounds;
                        minY[lane] = box.minimum.y; maxY[lane] = box.maximum.y;
                        minZ[lane] = box.minimum.z; maxZ[lane] = box.maximum.z;
                    }
                    const Aabb &box = proxies[first].bounds;
                    uint32x4_t matches = vcleq_f32(vld1q_f32(minY), vdupq_n_f32(box.maximum.y));
                    matches = vandq_u32(matches, vcgeq_f32(vld1q_f32(maxY), vdupq_n_f32(box.minimum.y)));
                    matches = vandq_u32(matches, vcleq_f32(vld1q_f32(minZ), vdupq_n_f32(box.maximum.z)));
                    matches = vandq_u32(matches, vcgeq_f32(vld1q_f32(maxZ), vdupq_n_f32(box.minimum.z)));
                    std::uint32_t lanes[4];
                    vst1q_u32(lanes, matches);
                    for (int lane = 0; lane < 4; ++lane)
                        if (lanes[lane] && proxies[second + lane].bounds.maximum.x >= box.minimum.x &&
                            !(fixedFirst && proxies[second + lane].fixed))
                            candidates.emplace_back(std::min(proxies[first].index, proxies[second + lane].index),
                                                    std::max(proxies[first].index, proxies[second + lane].index));
                }
            }
#elif defined(YORK_PHYSICS_SSE2)
            if (useSimd) {
                // The NEON kernel above, lane for lane: same tests, same pair order.
                for (; second + 4 <= proxies.size() &&
                       proxies[second + 3].bounds.minimum.x <= proxies[first].bounds.maximum.x; second += 4) {
                    alignas(16) float minY[4], maxY[4], minZ[4], maxZ[4];
                    for (int lane = 0; lane < 4; ++lane) {
                        const Aabb &box = proxies[second + lane].bounds;
                        minY[lane] = box.minimum.y; maxY[lane] = box.maximum.y;
                        minZ[lane] = box.minimum.z; maxZ[lane] = box.maximum.z;
                    }
                    const Aabb &box = proxies[first].bounds;
                    __m128 matches = _mm_cmple_ps(_mm_load_ps(minY), _mm_set1_ps(box.maximum.y));
                    matches = _mm_and_ps(matches, _mm_cmpge_ps(_mm_load_ps(maxY), _mm_set1_ps(box.minimum.y)));
                    matches = _mm_and_ps(matches, _mm_cmple_ps(_mm_load_ps(minZ), _mm_set1_ps(box.maximum.z)));
                    matches = _mm_and_ps(matches, _mm_cmpge_ps(_mm_load_ps(maxZ), _mm_set1_ps(box.minimum.z)));
                    const int lanes = _mm_movemask_ps(matches);
                    for (int lane = 0; lane < 4; ++lane)
                        if ((lanes & (1 << lane)) && proxies[second + lane].bounds.maximum.x >= box.minimum.x &&
                            !(fixedFirst && proxies[second + lane].fixed))
                            candidates.emplace_back(std::min(proxies[first].index, proxies[second + lane].index),
                                                    std::max(proxies[first].index, proxies[second + lane].index));
                }
            }
#else
            (void)useSimd;
#endif
            for (; second < proxies.size(); ++second) {
                if (proxies[second].bounds.minimum.x > proxies[first].bounds.maximum.x)
                    break;
                if (!(fixedFirst && proxies[second].fixed) && overlaps(proxies[first].bounds, proxies[second].bounds))
                    candidates.emplace_back(std::min(proxies[first].index, proxies[second].index),
                                            std::max(proxies[first].index, proxies[second].index));
            }
        }
        std::sort(candidates.begin(), candidates.end());
        return candidates;
    }

    bool overlaps(const Aabb &a, const Aabb &b) {
        return a.minimum.x <= b.maximum.x && a.maximum.x >= b.minimum.x &&
               a.minimum.y <= b.maximum.y && a.maximum.y >= b.minimum.y &&
               a.minimum.z <= b.maximum.z && a.maximum.z >= b.minimum.z;
    }
}
