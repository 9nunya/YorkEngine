#include "engine/physics/detail/convex.hxx"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <type_traits>
#include <vector>

#include <glm/gtx/norm.hpp>

namespace york::engine::physics::detail {
    namespace {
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

        // At most four support points, stored inline: GJK never needs more.
        struct Simplex {
            SupportPoint points[4];
            std::size_t count{0};
            void push_back(const SupportPoint &point) { points[count++] = point; }
            [[nodiscard]] std::size_t size() const noexcept { return count; }
            [[nodiscard]] const SupportPoint &back() const noexcept { return points[count - 1]; }
            const SupportPoint &operator[](std::size_t index) const noexcept { return points[index]; }
            void set(const SupportPoint &first) { points[0] = first; count = 1; }
            void set(const SupportPoint &first, const SupportPoint &second) {
                points[0] = first; points[1] = second; count = 2;
            }
            void set(const SupportPoint &first, const SupportPoint &second, const SupportPoint &third) {
                points[0] = first; points[1] = second; points[2] = third; count = 3;
            }
        };

        glm::vec3 perpendicular(glm::vec3 direction) {
            const glm::vec3 axis = std::abs(direction.x) < std::abs(direction.y)
                ? glm::vec3{1.0f, 0.0f, 0.0f} : glm::vec3{0.0f, 1.0f, 0.0f};
            return glm::cross(direction, axis);
        }

        bool updateSimplex(Simplex &simplex, glm::vec3 &direction) {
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
                    simplex.set(SupportPoint{simplex.back()});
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
                        simplex.set(pointC, pointA);
                        direction = glm::cross(glm::cross(ac, ao), ac);
                    } else {
                        simplex.set(pointB, pointA);
                        return updateSimplex(simplex, direction);
                    }
                } else if (glm::dot(glm::cross(ab, normal), ao) > 0.0f) {
                    simplex.set(pointB, pointA);
                    return updateSimplex(simplex, direction);
                } else if (glm::dot(normal, ao) > 0.0f) {
                    direction = normal;
                } else {
                    simplex.set(pointB, pointC, pointA);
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
                simplex.set(pointC, pointB, pointA);
                direction = abc;
            } else if (glm::dot(acd, ao) > 0.0f) {
                simplex.set(pointD, pointC, pointA);
                direction = acd;
            } else if (glm::dot(adb, ao) > 0.0f) {
                simplex.set(pointB, pointD, pointA);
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

        // Reused across calls on one thread: clearing keeps the capacity.
        struct EpaScratch {
            std::vector<SupportPoint> points;
            std::vector<Face> faces;
            std::vector<std::pair<int, int>> edges;
        };

        bool penetration(const CollisionGeometry &a, const PFrame &poseA,
                         const CollisionGeometry &b, const PFrame &poseB,
                         const Simplex &simplex, ShapeContact &contact) {
            thread_local EpaScratch scratch;
            std::vector<SupportPoint> &points = scratch.points;
            std::vector<Face> &faces = scratch.faces;
            std::vector<std::pair<int, int>> &edges = scratch.edges;
            points.assign(simplex.points, simplex.points + simplex.count);
            faces.clear();
            for (const auto &indices : std::array<std::array<int, 3>, 4>{{{0, 1, 2}, {0, 3, 1}, {0, 2, 3}, {1, 3, 2}}}) {
                Face face;
                if (makeFace(points, indices[0], indices[1], indices[2], face))
                    faces.push_back(face);
            }
            // 68 points close with at most 132 faces. More means rounding tore the
            // surface, after which every step can multiply the faces until the
            // game hangs. The shapes do overlap: settle for the closest face.
            constexpr std::size_t kMaxFaces = 256;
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
                edges.clear();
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

    bool convexContact(const CollisionGeometry &a, const PFrame &poseA,
                       const CollisionGeometry &b, const PFrame &poseB, ShapeContact &contact) {
        glm::vec3 direction = poseB.position - poseA.position;
        if (glm::length2(direction) < 1e-16f)
            direction = {1.0f, 0.0f, 0.0f};
        Simplex simplex;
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
