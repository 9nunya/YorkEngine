#include "engine/physics/detail/queries.hxx"

#include "engine/physics/detail/hull_cache.hxx"

#include <algorithm>
#include <cmath>
#include <limits>
#include <type_traits>

#include <glm/gtx/norm.hpp>

namespace york::engine::physics::detail {
    namespace {
        struct DistanceResult {
            float distance;
            glm::vec3 normal;
        };

        glm::vec3 closestOnTriangle(glm::vec3 p, glm::vec3 a, glm::vec3 b, glm::vec3 c) {
            const glm::vec3 ab = b - a, ac = c - a, ap = p - a;
            const float d1 = glm::dot(ab, ap), d2 = glm::dot(ac, ap);
            if (d1 <= 0.0f && d2 <= 0.0f) return a;
            const glm::vec3 bp = p - b;
            const float d3 = glm::dot(ab, bp), d4 = glm::dot(ac, bp);
            if (d3 >= 0.0f && d4 <= d3) return b;
            const float vc = d1 * d4 - d3 * d2;
            if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) return a + ab * (d1 / (d1 - d3));
            const glm::vec3 cp = p - c;
            const float d5 = glm::dot(ab, cp), d6 = glm::dot(ac, cp);
            if (d6 >= 0.0f && d5 <= d6) return c;
            const float vb = d5 * d2 - d1 * d6;
            if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) return a + ac * (d2 / (d2 - d6));
            const float va = d3 * d6 - d5 * d4;
            if (va <= 0.0f && d4 - d3 >= 0.0f && d5 - d6 >= 0.0f)
                return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
            const float inverse = 1.0f / (va + vb + vc);
            return a + ab * (vb * inverse) + ac * (vc * inverse);
        }

        DistanceResult pointDistance(const Shapes::Sphere &shape, glm::vec3 point, const CookedHull *) {
            const float length = glm::length(point);
            return {length - shape.radius, length > 1e-8f ? point / length : glm::vec3{1, 0, 0}};
        }

        DistanceResult pointDistance(const Shapes::Capsule &shape, glm::vec3 point, const CookedHull *) {
            const glm::vec3 closest{0.0f, glm::clamp(point.y, -shape.height * 0.5f,
                                                     shape.height * 0.5f), 0.0f};
            const glm::vec3 delta = point - closest;
            const float length = glm::length(delta);
            return {length - shape.radius, length > 1e-8f ? delta / length : glm::vec3{1, 0, 0}};
        }

        DistanceResult pointDistance(const Shapes::Box &shape, glm::vec3 point, const CookedHull *) {
            const glm::vec3 half{shape.length * 0.5f, shape.height * 0.5f, shape.width * 0.5f};
            const glm::vec3 delta = point - glm::clamp(point, -half, half);
            const float length = glm::length(delta);
            if (length > 1e-8f) return {length, delta / length};
            const glm::vec3 gap = half - glm::abs(point);
            int axis = gap.x < gap.y ? 0 : 1;
            if (gap.z < gap[axis]) axis = 2;
            glm::vec3 normal{0.0f};
            normal[axis] = point[axis] >= 0.0f ? 1.0f : -1.0f;
            return {-gap[axis], normal};
        }

        DistanceResult pointDistance(const Shapes::ConvexHull &shape, glm::vec3 point, const CookedHull *cooked) {
            float nearestSquared = std::numeric_limits<float>::infinity();
            float largestPlane = -std::numeric_limits<float>::infinity();
            glm::vec3 nearest{}, planeNormal{};
            if (cooked != nullptr && cooked->sweepsReady && cooked->points.size() == shape.points.size()) {
                for (const SweepFace &face : cooked->sweepFaces) {
                    const glm::vec3 a = face.a, b = face.b, c = face.c;
                    const glm::vec3 normal = face.normal;
                    const float plane = glm::dot(normal, point - a);
                    if (plane > largestPlane) { largestPlane = plane; planeNormal = normal; }
                    const glm::vec3 surface = closestOnTriangle(point, a, b, c);
                    const float squared = glm::length2(point - surface);
                    if (squared < nearestSquared) { nearestSquared = squared; nearest = surface; }
                }
                if (largestPlane <= 0.0f) return {largestPlane, planeNormal};
                const float distance = std::sqrt(nearestSquared);
                return {distance, distance > 1e-8f ? (point - nearest) / distance : planeNormal};
            }
            {
                const std::uint64_t n = shape.points.size();
                auto &counters = hullCounters();
                counters.fallbacks.fetch_add(1, std::memory_order_relaxed);
                counters.tripleClassifications.fetch_add(n * (n > 0 ? n - 1 : 0) * (n > 1 ? n - 2 : 0) / 6,
                                                         std::memory_order_relaxed);
            }
            for (std::size_t i = 0; i < shape.points.size(); ++i) {
                for (std::size_t j = i + 1; j < shape.points.size(); ++j) {
                    for (std::size_t k = j + 1; k < shape.points.size(); ++k) {
                        const glm::vec3 a = shape.points[i], b = shape.points[j], c = shape.points[k];
                        glm::vec3 normal = glm::cross(b - a, c - a);
                        const float length = glm::length(normal);
                        if (length < 1e-8f) continue;
                        normal /= length;
                        bool positive = false, negative = false;
                        for (const glm::vec3 vertex : shape.points) {
                            const float side = glm::dot(normal, vertex - a);
                            positive |= side > 1e-5f;
                            negative |= side < -1e-5f;
                        }
                        if (positive && negative) continue;
                        if (positive) normal = -normal;
                        const float plane = glm::dot(normal, point - a);
                        if (plane > largestPlane) { largestPlane = plane; planeNormal = normal; }
                        const glm::vec3 surface = closestOnTriangle(point, a, b, c);
                        const float squared = glm::length2(point - surface);
                        if (squared < nearestSquared) { nearestSquared = squared; nearest = surface; }
                    }
                }
            }
            if (largestPlane <= 0.0f) return {largestPlane, planeNormal};
            const float distance = std::sqrt(nearestSquared);
            return {distance, distance > 1e-8f ? (point - nearest) / distance : planeNormal};
        }
    }

    std::optional<RayHit> sweepSphereCollider(const Collider &collider, const PFrame &bodyPose,
                                               glm::vec3 origin, float radius,
                                               glm::vec3 direction, float maxDistance,
                                               const CookedHull *cooked) {
        const PFrame pose = compose(bodyPose, collider.localPose);
        const PFrame inverse = pose.inverse();
        const glm::vec3 start = inverse.transformPoint(origin);
        const glm::vec3 localDirection = inverse.rotation * direction;
        float distance = 0.0f;
        for (int iteration = 0; iteration < 128; ++iteration) {
            const glm::vec3 point = start + localDirection * distance;
            const DistanceResult result = std::visit([&](const auto &shape) {
                return pointDistance(shape, point, cooked);
            }, collider.geometry);
            const float separation = result.distance - radius;
            if (separation <= 1e-5f)
                return RayHit{distance, pose.rotation * result.normal};
            // Distance is a conservative lower bound along the ray.
            distance += separation;
            if (distance > maxDistance)
                return std::nullopt;
        }
        return std::nullopt;
    }
}
