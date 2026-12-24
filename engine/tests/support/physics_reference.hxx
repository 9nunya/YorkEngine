// Test-only reference: the query kernels exactly as they were before the hull
// cache (engine rev dd50965, queries.cxx and sweep.cxx copied verbatim apart
// from the namespace). PhysicsParityTest and PhysicsBenchmark compare the
// shipping implementation against these bit for bit.
#ifndef YORK_TESTS_PHYSICS_REFERENCE_HXX
#define YORK_TESTS_PHYSICS_REFERENCE_HXX

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <type_traits>

#include <glm/gtx/norm.hpp>

#include "engine/physics/bodies.hxx"
#include "engine/physics/detail/queries.hxx"
#include "engine/physics/detail/collision.hxx"
#include <array>
#include <vector>

namespace york::engine::physics::reference {
    using detail::RayHit;



    namespace queries_ref {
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
                                     const Shapes::ConvexHull &hull, float maxDistance) {
            float enter = -std::numeric_limits<float>::infinity();
            float exit = std::numeric_limits<float>::infinity();
            glm::vec3 enterNormal{}, exitNormal{};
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
    using namespace queries_ref;

    inline std::optional<RayHit> rayCastCollider(const Collider &collider, const PFrame &bodyPose,
                                          glm::vec3 origin, glm::vec3 direction, float maxDistance) {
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
                return rayHull(localOrigin, localDirection, shape, maxDistance);
        }, collider.geometry);
        if (result)
            result->normal = pose.rotation * result->normal;
        return result;
    }





    namespace sweep_ref {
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

        DistanceResult pointDistance(const Shapes::Sphere &shape, glm::vec3 point) {
            const float length = glm::length(point);
            return {length - shape.radius, length > 1e-8f ? point / length : glm::vec3{1, 0, 0}};
        }

        DistanceResult pointDistance(const Shapes::Capsule &shape, glm::vec3 point) {
            const glm::vec3 closest{0.0f, glm::clamp(point.y, -shape.height * 0.5f,
                                                     shape.height * 0.5f), 0.0f};
            const glm::vec3 delta = point - closest;
            const float length = glm::length(delta);
            return {length - shape.radius, length > 1e-8f ? delta / length : glm::vec3{1, 0, 0}};
        }

        DistanceResult pointDistance(const Shapes::Box &shape, glm::vec3 point) {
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

        DistanceResult pointDistance(const Shapes::ConvexHull &shape, glm::vec3 point) {
            float nearestSquared = std::numeric_limits<float>::infinity();
            float largestPlane = -std::numeric_limits<float>::infinity();
            glm::vec3 nearest{}, planeNormal{};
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

    using namespace sweep_ref;

    inline std::optional<RayHit> sweepSphereCollider(const Collider &collider, const PFrame &bodyPose,
                                               glm::vec3 origin, float radius,
                                               glm::vec3 direction, float maxDistance) {
        const PFrame pose = compose(bodyPose, collider.localPose);
        const PFrame inverse = pose.inverse();
        const glm::vec3 start = inverse.transformPoint(origin);
        const glm::vec3 localDirection = inverse.rotation * direction;
        float distance = 0.0f;
        for (int iteration = 0; iteration < 128; ++iteration) {
            const glm::vec3 point = start + localDirection * distance;
            const DistanceResult result = std::visit([&](const auto &shape) {
                return pointDistance(shape, point);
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


    // ---- convex.cxx (GJK/EPA) as of rev dd50965 ----
    using detail::ShapeContact;




    namespace convex_ref {
        struct SupportPoint {
            glm::vec3 difference;
            glm::vec3 pointA;
            glm::vec3 pointB;
        };

        glm::vec3 support(const CollisionGeometry &geometry, const PFrame &pose, glm::vec3 direction) {
            const glm::vec3 localDirection = glm::conjugate(pose.rotation) * direction;
            const glm::vec3 point = std::visit([&](const auto &shape) -> glm::vec3 {
                using Shape = std::decay_t<decltype(shape)>;
                if constexpr (std::is_same_v<Shape, Shapes::Box>) {
                    return {localDirection.x >= 0.0f ? shape.length * 0.5f : -shape.length * 0.5f,
                            localDirection.y >= 0.0f ? shape.height * 0.5f : -shape.height * 0.5f,
                            localDirection.z >= 0.0f ? shape.width * 0.5f : -shape.width * 0.5f};
                } else if constexpr (std::is_same_v<Shape, Shapes::Sphere>) {
                    return glm::normalize(localDirection) * shape.radius;
                } else if constexpr (std::is_same_v<Shape, Shapes::Capsule>) {
                    const glm::vec3 cap{0.0f, localDirection.y >= 0.0f ? shape.height * 0.5f : -shape.height * 0.5f, 0.0f};
                    return cap + glm::normalize(localDirection) * shape.radius;
                } else {
                    return *std::max_element(shape.points.begin(), shape.points.end(),
                        [&](glm::vec3 left, glm::vec3 right) {
                            return glm::dot(left, localDirection) < glm::dot(right, localDirection);
                        });
                }
            }, geometry);
            return pose.transformPoint(point);
        }

        SupportPoint minkowskiSupport(const CollisionGeometry &a, const PFrame &poseA,
                                      const CollisionGeometry &b, const PFrame &poseB, glm::vec3 direction) {
            if (glm::length2(direction) < 1e-16f)
                direction = {1.0f, 0.0f, 0.0f};
            const glm::vec3 pointA = support(a, poseA, direction);
            const glm::vec3 pointB = support(b, poseB, -direction);
            return {pointA - pointB, pointA, pointB};
        }

        glm::vec3 perpendicular(glm::vec3 direction) {
            const glm::vec3 axis = std::abs(direction.x) < std::abs(direction.y)
                ? glm::vec3{1.0f, 0.0f, 0.0f} : glm::vec3{0.0f, 1.0f, 0.0f};
            return glm::cross(direction, axis);
        }

        bool updateSimplex(std::vector<SupportPoint> &simplex, glm::vec3 &direction) {
            const glm::vec3 a = simplex.back().difference;
            const glm::vec3 ao = -a;
            if (simplex.size() == 2) {
                const glm::vec3 b = simplex[0].difference;
                const glm::vec3 ab = b - a;
                if (glm::dot(ab, ao) > 0.0f) {
                    direction = glm::cross(glm::cross(ab, ao), ab);
                    if (glm::length2(direction) < 1e-16f)
                        direction = perpendicular(ab);
                } else {
                    simplex = {simplex.back()};
                    direction = ao;
                }
                return false;
            }
            if (simplex.size() == 3) {
                const SupportPoint pointA = simplex[2], pointB = simplex[1], pointC = simplex[0];
                const glm::vec3 ab = pointB.difference - a;
                const glm::vec3 ac = pointC.difference - a;
                const glm::vec3 normal = glm::cross(ab, ac);
                if (glm::dot(glm::cross(normal, ac), ao) > 0.0f) {
                    if (glm::dot(ac, ao) > 0.0f) {
                        simplex = {pointC, pointA};
                        direction = glm::cross(glm::cross(ac, ao), ac);
                    } else {
                        simplex = {pointB, pointA};
                        return updateSimplex(simplex, direction);
                    }
                } else if (glm::dot(glm::cross(ab, normal), ao) > 0.0f) {
                    simplex = {pointB, pointA};
                    return updateSimplex(simplex, direction);
                } else if (glm::dot(normal, ao) > 0.0f) {
                    direction = normal;
                } else {
                    simplex = {pointB, pointC, pointA};
                    direction = -normal;
                }
                if (glm::length2(direction) < 1e-16f)
                    direction = perpendicular(ab);
                return false;
            }
            const SupportPoint pointA = simplex[3], pointB = simplex[2];
            const SupportPoint pointC = simplex[1], pointD = simplex[0];
            const glm::vec3 ab = pointB.difference - a;
            const glm::vec3 ac = pointC.difference - a;
            const glm::vec3 ad = pointD.difference - a;
            glm::vec3 abc = glm::cross(ab, ac);
            glm::vec3 acd = glm::cross(ac, ad);
            glm::vec3 adb = glm::cross(ad, ab);
            if (glm::dot(abc, ad) > 0.0f) abc = -abc;
            if (glm::dot(acd, ab) > 0.0f) acd = -acd;
            if (glm::dot(adb, ac) > 0.0f) adb = -adb;
            if (glm::dot(abc, ao) > 0.0f) {
                simplex = {pointC, pointB, pointA};
                direction = abc;
            } else if (glm::dot(acd, ao) > 0.0f) {
                simplex = {pointD, pointC, pointA};
                direction = acd;
            } else if (glm::dot(adb, ao) > 0.0f) {
                simplex = {pointB, pointD, pointA};
                direction = adb;
            } else {
                return true;
            }
            return false;
        }

        struct Face {
            int a, b, c;
            glm::vec3 normal;
            float distance;
        };

        bool makeFace(const std::vector<SupportPoint> &points, int a, int b, int c, Face &face) {
            glm::vec3 normal = glm::cross(points[b].difference - points[a].difference,
                                          points[c].difference - points[a].difference);
            if (glm::length2(normal) < 1e-16f)
                return false;
            normal = glm::normalize(normal);
            float distance = glm::dot(normal, points[a].difference);
            if (distance < 0.0f) {
                std::swap(b, c);
                normal = -normal;
                distance = -distance;
            }
            face = {a, b, c, normal, distance};
            return true;
        }

        ShapeContact faceContact(const std::vector<SupportPoint> &points, const Face &face) {
            const SupportPoint &a = points[face.a], &b = points[face.b], &c = points[face.c];
            const glm::vec3 projected = face.normal * face.distance;
            const glm::vec3 v0 = b.difference - a.difference;
            const glm::vec3 v1 = c.difference - a.difference;
            const glm::vec3 v2 = projected - a.difference;
            const float d00 = glm::dot(v0, v0), d01 = glm::dot(v0, v1), d11 = glm::dot(v1, v1);
            const float d20 = glm::dot(v2, v0), d21 = glm::dot(v2, v1);
            const float denominator = d00 * d11 - d01 * d01;
            float v = 0.0f, w = 0.0f;
            if (std::abs(denominator) > 1e-16f) {
                v = (d11 * d20 - d01 * d21) / denominator;
                w = (d00 * d21 - d01 * d20) / denominator;
            }
            const float u = 1.0f - v - w;
            const glm::vec3 pointA = a.pointA * u + b.pointA * v + c.pointA * w;
            const glm::vec3 pointB = a.pointB * u + b.pointB * v + c.pointB * w;
            return {face.normal, face.distance, (pointA + pointB) * 0.5f};
        }

        bool penetration(const CollisionGeometry &a, const PFrame &poseA,
                         const CollisionGeometry &b, const PFrame &poseB,
                         std::vector<SupportPoint> points, ShapeContact &contact) {
            std::vector<Face> faces;
            for (const auto &indices : std::array<std::array<int, 3>, 4>{{{0, 1, 2}, {0, 3, 1}, {0, 2, 3}, {1, 3, 2}}}) {
                Face face;
                if (makeFace(points, indices[0], indices[1], indices[2], face))
                    faces.push_back(face);
            }
            constexpr std::size_t kMaxFaces = 256;   // as in convex.cxx: without it, a torn surface hangs
            for (int iteration = 0; iteration < 64 && !faces.empty(); ++iteration) {
                const auto closest = std::min_element(faces.begin(), faces.end(),
                    [](const Face &left, const Face &right) { return left.distance < right.distance; });
                const Face face = *closest;
                const SupportPoint next = minkowskiSupport(a, poseA, b, poseB, face.normal);
                if (glm::dot(next.difference, face.normal) - face.distance < 1e-4f || faces.size() > kMaxFaces) {
                    contact = faceContact(points, face);
                    return true;
                }
                const int nextIndex = static_cast<int>(points.size());
                points.push_back(next);
                std::vector<std::pair<int, int>> edges;
                const auto addEdge = [&](int start, int end) {
                    const auto reverse = std::find(edges.begin(), edges.end(), std::pair{end, start});
                    if (reverse != edges.end()) edges.erase(reverse);
                    else edges.emplace_back(start, end);
                };
                for (auto it = faces.begin(); it != faces.end();) {
                    if (glm::dot(it->normal, next.difference - points[it->a].difference) > 1e-6f) {
                        addEdge(it->a, it->b); addEdge(it->b, it->c); addEdge(it->c, it->a);
                        it = faces.erase(it);
                    } else ++it;
                }
                for (const auto &[start, end] : edges) {
                    Face newFace;
                    if (makeFace(points, start, end, nextIndex, newFace))
                        faces.push_back(newFace);
                }
            }
            return false;
        }
    }

    using namespace convex_ref;
    inline bool convexContact(const CollisionGeometry &a, const PFrame &poseA,
                       const CollisionGeometry &b, const PFrame &poseB, ShapeContact &contact) {
        glm::vec3 direction = poseB.position - poseA.position;
        if (glm::length2(direction) < 1e-16f)
            direction = {1.0f, 0.0f, 0.0f};
        std::vector<SupportPoint> simplex;
        simplex.reserve(4);
        simplex.push_back(minkowskiSupport(a, poseA, b, poseB, direction));
        direction = -simplex.back().difference;
        for (int iteration = 0; iteration < 64; ++iteration) {
            const SupportPoint point = minkowskiSupport(a, poseA, b, poseB, direction);
            if (glm::dot(point.difference, direction) <= 0.0f)
                return false;
            simplex.push_back(point);
            if (updateSimplex(simplex, direction))
                return penetration(a, poseA, b, poseB, simplex, contact);
        }
        return false;
    }

}

#endif // YORK_TESTS_PHYSICS_REFERENCE_HXX
