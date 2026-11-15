#include "engine/physics/detail/collision.hxx"

#include <algorithm>
#include <limits>
#include <type_traits>

#if defined(YORK_PHYSICS_SIMD) && (defined(__ARM_NEON) || defined(__ARM_NEON__))
#include <arm_neon.h>
#define YORK_PHYSICS_NEON 1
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

    bool simdBroadphaseAvailable() noexcept {
#if defined(YORK_PHYSICS_NEON)
        return true;
#else
        return false;
#endif
    }

    std::vector<std::pair<std::size_t, std::size_t>> candidatePairs(const std::vector<RigidBody *> &bodies,
                                                                    bool useSimd) {
        struct Proxy { Aabb bounds; std::size_t index; };
        std::vector<Proxy> proxies;
        proxies.reserve(bodies.size());
        for (std::size_t index = 0; index < bodies.size(); ++index) {
            const RigidBody &body = *bodies[index];
            if (body.colliders.empty())
                continue;
            Aabb combined = bounds(body.colliders.front(), body.worldPose);
            for (std::size_t child = 1; child < body.colliders.size(); ++child) {
                const Aabb next = bounds(body.colliders[child], body.worldPose);
                combined.minimum = glm::min(combined.minimum, next.minimum);
                combined.maximum = glm::max(combined.maximum, next.maximum);
            }
            proxies.push_back({combined, index});
        }
        std::sort(proxies.begin(), proxies.end(), [](const Proxy &a, const Proxy &b) {
            return a.bounds.minimum.x == b.bounds.minimum.x ? a.index < b.index :
                   a.bounds.minimum.x < b.bounds.minimum.x;
        });
        std::vector<std::pair<std::size_t, std::size_t>> candidates;
        for (std::size_t first = 0; first < proxies.size(); ++first) {
            std::size_t second = first + 1;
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
                        if (lanes[lane] && proxies[second + lane].bounds.maximum.x >= box.minimum.x)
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
                if (overlaps(proxies[first].bounds, proxies[second].bounds))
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
