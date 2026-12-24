#include "engine/physics/detail/queries.hxx"

#include "engine/physics/detail/hull_cache.hxx"

#include <algorithm>
#include <cmath>
#include <limits>
#include <type_traits>

namespace york::engine::physics::detail {
    namespace {
        std::optional<RayHit> raySphere(glm::vec3 origin, glm::vec3 direction,
                                        glm::vec3 center, float radius, float maxDistance) {
            const glm::vec3 offset = origin - center;
            const float projection = glm::dot(offset, direction);
            const float discriminant = projection * projection - glm::dot(offset, offset) + radius * radius;
            if (discriminant < 0.0f)
                return std::nullopt;
            const float root = std::sqrt(discriminant);
            float distance = -projection - root;
            if (distance < 0.0f)
                distance = -projection + root;
            if (distance < 0.0f || distance > maxDistance)
                return std::nullopt;
            return RayHit{distance, glm::normalize(origin + direction * distance - center)};
        }

        std::optional<RayHit> rayBox(glm::vec3 origin, glm::vec3 direction,
                                     glm::vec3 halfSize, float maxDistance) {
            float enter = -std::numeric_limits<float>::infinity();
            float exit = std::numeric_limits<float>::infinity();
            glm::vec3 enterNormal{}, exitNormal{};
            for (int axis = 0; axis < 3; ++axis) {
                if (std::abs(direction[axis]) < 1e-8f) {
                    if (origin[axis] < -halfSize[axis] || origin[axis] > halfSize[axis])
                        return std::nullopt;
                    continue;
                }
                float near = (-halfSize[axis] - origin[axis]) / direction[axis];
                float far = (halfSize[axis] - origin[axis]) / direction[axis];
                glm::vec3 normal{};
                normal[axis] = -1.0f;
                if (near > far) {
                    std::swap(near, far);
                    normal = -normal;
                }
                if (near > enter) { enter = near; enterNormal = normal; }
                if (far < exit) { exit = far; exitNormal = -normal; }
                if (enter > exit)
                    return std::nullopt;
            }
            const float distance = enter >= 0.0f ? enter : exit;
            if (distance < 0.0f || distance > maxDistance)
                return std::nullopt;
            return RayHit{distance, enter >= 0.0f ? enterNormal : exitNormal};
        }

        std::optional<RayHit> rayCapsule(glm::vec3 origin, glm::vec3 direction,
                                         const Shapes::Capsule &capsule, float maxDistance) {
            const float half = capsule.height * 0.5f;
            std::optional<RayHit> closest;
            const auto considerCap = [&](float centerY, bool top) {
                const glm::vec3 center{0.0f, centerY, 0.0f};
                const glm::vec3 offset = origin - center;
                const float projection = glm::dot(offset, direction);
                const float discriminant = projection * projection - glm::dot(offset, offset) +
                                           capsule.radius * capsule.radius;
                if (discriminant < 0.0f)
                    return;
                const float root = std::sqrt(discriminant);
                for (float distance : {-projection - root, -projection + root}) {
                    if (distance < 0.0f || distance > maxDistance ||
                        (closest && distance >= closest->distance))
                        continue;
                    const glm::vec3 point = origin + direction * distance;
                    if ((top && point.y >= half) || (!top && point.y <= -half))
                        closest = RayHit{distance, glm::normalize(point - center)};
                }
            };
            considerCap(half, true);
            considerCap(-half, false);

            const float a = direction.x * direction.x + direction.z * direction.z;
            const float b = origin.x * direction.x + origin.z * direction.z;
            const float c = origin.x * origin.x + origin.z * origin.z - capsule.radius * capsule.radius;
            const float discriminant = b * b - a * c;
            if (a > 1e-12f && discriminant >= 0.0f) {
                const float root = std::sqrt(discriminant);
                for (float distance : {(-b - root) / a, (-b + root) / a}) {
                    if (distance < 0.0f || distance > maxDistance || (closest && distance >= closest->distance))
                        continue;
                    const glm::vec3 point = origin + direction * distance;
                    if (point.y >= -half && point.y <= half)
                        closest = RayHit{distance, glm::normalize(glm::vec3{point.x, 0.0f, point.z})};
                }
            }
            return closest;
        }
        // Enumerate supporting planes of the point cloud and clip the ray to
        // their half-spaces. This avoids assuming a particular hull winding.
        std::optional<RayHit> rayHull(glm::vec3 origin, glm::vec3 direction,
                                     const Shapes::ConvexHull &hull, float maxDistance,
                                     const CookedHull *cooked) {
            float enter = -std::numeric_limits<float>::infinity();
            float exit = std::numeric_limits<float>::infinity();
            glm::vec3 enterNormal{}, exitNormal{};
            auto &counters = hullCounters();
            counters.exactHullTests.fetch_add(1, std::memory_order_relaxed);
            if (cooked != nullptr && cooked->raysReady && cooked->points.size() == hull.points.size()) {
                // Same clip as the streaming path below over the faces it
                // would have accepted, in the order it would have visited them.
                for (const RayFace &face : cooked->rayFaces) {
                    const glm::vec3 normal = face.normal;
                    const float distanceToPlane = glm::dot(normal, face.vertex - origin);
                    const float denominator = glm::dot(normal, direction);
                    if (std::abs(denominator) < 1e-8f) {
                        if (distanceToPlane < 0.0f)
                            return std::nullopt;
                        continue;
                    }
                    const float distance = distanceToPlane / denominator;
                    if (denominator < 0.0f && distance > enter) {
                        enter = distance;
                        enterNormal = normal;
                    } else if (denominator > 0.0f && distance < exit) {
                        exit = distance;
                        exitNormal = normal;
                    }
                    if (enter > exit)
                        return std::nullopt;
                }
                const float distance = enter >= 0.0f ? enter : exit;
                if (!std::isfinite(distance) || distance < 0.0f || distance > maxDistance)
                    return std::nullopt;
                return RayHit{distance, enter >= 0.0f ? enterNormal : exitNormal};
            }
            const std::uint64_t n = hull.points.size();
            counters.fallbacks.fetch_add(1, std::memory_order_relaxed);
            counters.tripleClassifications.fetch_add(n * (n > 0 ? n - 1 : 0) * (n > 1 ? n - 2 : 0) / 6,
                                                     std::memory_order_relaxed);
            for (std::size_t i = 0; i < hull.points.size(); ++i) {
                for (std::size_t j = i + 1; j < hull.points.size(); ++j) {
                    for (std::size_t k = j + 1; k < hull.points.size(); ++k) {
                        glm::vec3 normal = glm::cross(hull.points[j] - hull.points[i],
                                                      hull.points[k] - hull.points[i]);
                        const float length = glm::length(normal);
                        if (length < 1e-8f)
                            continue;
                        normal /= length;
                        const float plane = glm::dot(normal, hull.points[i]);
                        bool positive = false;
                        bool negative = false;
                        for (const glm::vec3 point : hull.points) {
                            const float side = glm::dot(normal, point) - plane;
                            positive |= side > 1e-5f;
                            negative |= side < -1e-5f;
                        }
                        if (positive && negative)
                            continue;
                        if (positive)
                            normal = -normal;
                        const float distanceToPlane = glm::dot(normal, hull.points[i] - origin);
                        const float denominator = glm::dot(normal, direction);
                        if (std::abs(denominator) < 1e-8f) {
                            if (distanceToPlane < 0.0f)
                                return std::nullopt;
                            continue;
                        }
                        const float distance = distanceToPlane / denominator;
                        if (denominator < 0.0f && distance > enter) {
                            enter = distance;
                            enterNormal = normal;
                        } else if (denominator > 0.0f && distance < exit) {
                            exit = distance;
                            exitNormal = normal;
                        }
                        if (enter > exit)
                            return std::nullopt;
                    }
                }
            }
            const float distance = enter >= 0.0f ? enter : exit;
            if (!std::isfinite(distance) || distance < 0.0f || distance > maxDistance)
                return std::nullopt;
            return RayHit{distance, enter >= 0.0f ? enterNormal : exitNormal};
        }
    }

    std::optional<RayHit> rayCastCollider(const Collider &collider, const PFrame &bodyPose,
                                          glm::vec3 origin, glm::vec3 direction, float maxDistance,
                                          const CookedHull *cooked) {
        const PFrame pose = compose(bodyPose, collider.localPose);
        const PFrame inverse = pose.inverse();
        const glm::vec3 localOrigin = inverse.transformPoint(origin);
        const glm::vec3 localDirection = inverse.rotation * direction;
        auto result = std::visit([&](const auto &shape) -> std::optional<RayHit> {
            using Shape = std::decay_t<decltype(shape)>;
            if constexpr (std::is_same_v<Shape, Shapes::Sphere>)
                return raySphere(localOrigin, localDirection, glm::vec3{0.0f}, shape.radius, maxDistance);
            else if constexpr (std::is_same_v<Shape, Shapes::Box>)
                return rayBox(localOrigin, localDirection,
                              {shape.length * 0.5f, shape.height * 0.5f, shape.width * 0.5f}, maxDistance);
            else if constexpr (std::is_same_v<Shape, Shapes::Capsule>)
                return rayCapsule(localOrigin, localDirection, shape, maxDistance);
            else
                return rayHull(localOrigin, localDirection, shape, maxDistance, cooked);
        }, collider.geometry);
        if (result)
            result->normal = pose.rotation * result->normal;
        return result;
    }
}
