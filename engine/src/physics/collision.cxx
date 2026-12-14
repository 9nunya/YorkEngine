#include "engine/physics/detail/collision.hxx"
#include "engine/physics/detail/convex.hxx"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <type_traits>

#include <glm/gtx/norm.hpp>

namespace york::engine::physics::detail {
    namespace {
        struct OrientedBox {
            glm::vec3 center;
            glm::mat3 axes;
            glm::vec3 halfSize;
        };

        struct WorldCapsule {
            glm::vec3 start;
            glm::vec3 end;
            float radius;
        };

        struct Manifold {
            glm::vec3 normal{};
            float penetration{};
            // A clipped box face has at most eight vertices; other pairs use one.
            std::array<glm::vec3, 8> points{};
            std::size_t count{};

            void add(glm::vec3 point) { points[count++] = point; }
        };

        OrientedBox worldBox(const Shapes::Box &shape, const PFrame &pose) {
            return {pose.position, glm::mat3_cast(pose.rotation),
                    {shape.length * 0.5f, shape.height * 0.5f, shape.width * 0.5f}};
        }

        WorldCapsule worldCapsule(const Shapes::Capsule &shape, const PFrame &pose) {
            const glm::vec3 halfAxis = pose.rotation * glm::vec3{0.0f, shape.height * 0.5f, 0.0f};
            return {pose.position - halfAxis, pose.position + halfAxis, shape.radius};
        }

        glm::vec3 closestPointOnSegment(glm::vec3 start, glm::vec3 end, glm::vec3 point) {
            const glm::vec3 segment = end - start;
            const float lengthSquared = glm::dot(segment, segment);
            const float fraction = lengthSquared > 1e-12f
                ? glm::clamp(glm::dot(point - start, segment) / lengthSquared, 0.0f, 1.0f)
                : 0.0f;
            return start + segment * fraction;
        }

        void closestPointsOnSegments(glm::vec3 startA, glm::vec3 endA,
                                     glm::vec3 startB, glm::vec3 endB,
                                     glm::vec3 &pointA, glm::vec3 &pointB) {
            const glm::vec3 directionA = endA - startA;
            const glm::vec3 directionB = endB - startB;
            const glm::vec3 offset = startA - startB;
            const float lengthA = glm::dot(directionA, directionA);
            const float lengthB = glm::dot(directionB, directionB);
            const float projectionB = glm::dot(directionB, offset);
            float fractionA = 0.0f;
            float fractionB = 0.0f;

            if (lengthA <= 1e-12f && lengthB <= 1e-12f) {
                pointA = startA;
                pointB = startB;
                return;
            }
            if (lengthA <= 1e-12f) {
                fractionB = glm::clamp(projectionB / lengthB, 0.0f, 1.0f);
            } else {
                const float projectionA = glm::dot(directionA, offset);
                if (lengthB <= 1e-12f) {
                    fractionA = glm::clamp(-projectionA / lengthA, 0.0f, 1.0f);
                } else {
                    const float directionsDot = glm::dot(directionA, directionB);
                    const float denominator = lengthA * lengthB - directionsDot * directionsDot;
                    if (denominator > 1e-12f)
                        fractionA = glm::clamp((directionsDot * projectionB - projectionA * lengthB) /
                                               denominator, 0.0f, 1.0f);
                    fractionB = (directionsDot * fractionA + projectionB) / lengthB;
                    if (fractionB < 0.0f) {
                        fractionB = 0.0f;
                        fractionA = glm::clamp(-projectionA / lengthA, 0.0f, 1.0f);
                    } else if (fractionB > 1.0f) {
                        fractionB = 1.0f;
                        fractionA = glm::clamp((directionsDot - projectionA) / lengthA, 0.0f, 1.0f);
                    }
                }
            }
            pointA = startA + directionA * fractionA;
            pointB = startB + directionB * fractionB;
        }

        // Used by spheres and by the rounded ends of capsules.
        bool collideRoundShapes(glm::vec3 centerA, float radiusA, glm::vec3 centerB,
                                float radiusB, Manifold &manifold) {
            const glm::vec3 offset = centerB - centerA;
            const float distanceSquared = glm::length2(offset);
            const float combinedRadius = radiusA + radiusB;
            if (distanceSquared >= combinedRadius * combinedRadius)
                return false;

            const float distance = std::sqrt(distanceSquared);
            manifold.normal = distance > 1e-6f ? offset / distance : glm::vec3{0.0f, 1.0f, 0.0f};
            manifold.penetration = combinedRadius - distance;
            manifold.add(centerA + manifold.normal * (radiusA - manifold.penetration * 0.5f));
            return true;
        }

        // The normal points from the sphere toward the box, including for an interior center.
        bool collideSphereBox(glm::vec3 center, float radius, const OrientedBox &box,
                              Manifold &manifold) {
            const glm::vec3 localCenter = glm::transpose(box.axes) * (center - box.center);
            glm::vec3 closest = glm::clamp(localCenter, -box.halfSize, box.halfSize);
            const glm::vec3 offset = closest - localCenter;
            const float distanceSquared = glm::length2(offset);
            if (distanceSquared > radius * radius)
                return false;

            if (distanceSquared > 1e-12f) {
                const float distance = std::sqrt(distanceSquared);
                manifold.normal = box.axes * (offset / distance);
                manifold.penetration = radius - distance;
                manifold.add(center + manifold.normal * (radius - manifold.penetration * 0.5f));
            } else {
                const glm::vec3 gap = box.halfSize - glm::abs(localCenter);
                int axis = gap.x < gap.y ? 0 : 1;
                if (gap.z < gap[axis])
                    axis = 2;
                const float sign = localCenter[axis] >= 0.0f ? 1.0f : -1.0f;
                // Correction moves the sphere toward the nearest exit, opposite this normal.
                manifold.normal = -sign * box.axes[axis];
                manifold.penetration = radius + gap[axis];
                closest = localCenter;
                closest[axis] = sign * box.halfSize[axis];
                manifold.add(box.center + box.axes * closest);
            }
            return true;
        }

        bool collideCapsuleBox(const WorldCapsule &capsule, const OrientedBox &box,
                               Manifold &manifold) {
            const glm::mat3 inverseAxes = glm::transpose(box.axes);
            const glm::vec3 localStart = inverseAxes * (capsule.start - box.center);
            const glm::vec3 localEnd = inverseAxes * (capsule.end - box.center);
            const glm::vec3 direction = localEnd - localStart;
            std::array<float, 8> breaks{0.0f, 1.0f};
            std::size_t count = 2;
            for (int axis = 0; axis < 3; ++axis) {
                if (std::abs(direction[axis]) < 1e-12f) continue;
                for (float side : {-box.halfSize[axis], box.halfSize[axis]}) {
                    const float t = (side - localStart[axis]) / direction[axis];
                    if (t > 0.0f && t < 1.0f) breaks[count++] = t;
                }
            }
            std::sort(breaks.begin(), breaks.begin() + count);
            // Between face crossings, squared segment-to-box distance is a
            // quadratic. Minimize each interval directly instead of 64 samples.
            float bestFraction = 1.0f;
            float bestDistance = std::numeric_limits<float>::max();
            for (std::size_t interval = 1; interval < count; ++interval) {
                const float lower = breaks[interval - 1], upper = breaks[interval];
                const glm::vec3 midpoint = localStart + direction * ((lower + upper) * 0.5f);
                float numerator = 0.0f, denominator = 0.0f;
                for (int axis = 0; axis < 3; ++axis) {
                    float face;
                    if (midpoint[axis] < -box.halfSize[axis]) face = -box.halfSize[axis];
                    else if (midpoint[axis] > box.halfSize[axis]) face = box.halfSize[axis];
                    else continue;
                    numerator += direction[axis] * (localStart[axis] - face);
                    denominator += direction[axis] * direction[axis];
                }
                const float t = denominator > 0.0f ? glm::clamp(-numerator / denominator, lower, upper) : upper;
                const glm::vec3 point = localStart + direction * t;
                const float distance = glm::length2(point - glm::clamp(point, -box.halfSize, box.halfSize));
                if (distance < bestDistance || (distance == bestDistance && t > bestFraction)) {
                    bestDistance = distance;
                    bestFraction = t;
                }
            }
            const glm::vec3 point = glm::mix(capsule.start, capsule.end, bestFraction);
            return collideSphereBox(point, capsule.radius, box, manifold);
        }

        bool collideBoxes(const OrientedBox &a, const OrientedBox &b, Manifold &manifold) {
            const glm::vec3 centerOffset = b.center - a.center;
            float minimumOverlap = std::numeric_limits<float>::max();
            glm::vec3 normal{};
            int referenceBox = -1;
            int referenceAxis = -1;
            int edgeA = -1, edgeB = -1;

            // Test all 15 SAT axes. Prefer a face when an edge axis is nearly
            // equivalent: nearly parallel edges otherwise make the normal jump.
            const auto testAxis = [&](glm::vec3 axis, int box, int face, int firstEdge, int secondEdge) {
                const float lengthSquared = glm::length2(axis);
                if (lengthSquared < 1e-10f)
                    return true;
                axis /= std::sqrt(lengthSquared);
                float radiusA = 0.0f, radiusB = 0.0f;
                for (int index = 0; index < 3; ++index) {
                    radiusA += a.halfSize[index] * std::abs(glm::dot(axis, a.axes[index]));
                    radiusB += b.halfSize[index] * std::abs(glm::dot(axis, b.axes[index]));
                }
                const float overlap = radiusA + radiusB - std::abs(glm::dot(centerOffset, axis));
                if (overlap <= 0.0f)
                    return false;
                if (overlap < minimumOverlap - (box < 0 ? 0.001f : 0.0f)) {
                    minimumOverlap = overlap;
                    normal = glm::dot(centerOffset, axis) >= 0.0f ? axis : -axis;
                    referenceBox = box;
                    referenceAxis = face;
                    edgeA = firstEdge;
                    edgeB = secondEdge;
                }
                return true;
            };
            for (int index = 0; index < 3; ++index)
                if (!testAxis(a.axes[index], 0, index, -1, -1) ||
                    !testAxis(b.axes[index], 1, index, -1, -1))
                    return false;
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 3; ++j)
                    if (!testAxis(glm::cross(a.axes[i], b.axes[j]), -1, -1, i, j))
                        return false;

            manifold.normal = normal;
            manifold.penetration = minimumOverlap;
            if (referenceBox < 0) {
                // Edge-edge contact: closest points on the two supporting edges.
                glm::vec3 centerA = a.center, centerB = b.center;
                for (int i = 0; i < 3; ++i) {
                    if (i != edgeA)
                        centerA += a.axes[i] * a.halfSize[i] * (glm::dot(a.axes[i], normal) >= 0.0f ? 1.0f : -1.0f);
                    if (i != edgeB)
                        centerB += b.axes[i] * b.halfSize[i] * (glm::dot(b.axes[i], normal) >= 0.0f ? -1.0f : 1.0f);
                }
                glm::vec3 pointA, pointB;
                closestPointsOnSegments(centerA - a.axes[edgeA] * a.halfSize[edgeA],
                    centerA + a.axes[edgeA] * a.halfSize[edgeA],
                    centerB - b.axes[edgeB] * b.halfSize[edgeB],
                    centerB + b.axes[edgeB] * b.halfSize[edgeB], pointA, pointB);
                manifold.add((pointA + pointB) * 0.5f);
                return true;
            }

            // Clip the incident face against the four side planes of the reference
            // face. Vertex containment alone misses crossed and slightly tilted faces.
            const OrientedBox &reference = referenceBox == 0 ? a : b;
            const OrientedBox &incident = referenceBox == 0 ? b : a;
            const glm::vec3 outward = referenceBox == 0 ? normal : -normal;
            int incidentAxis = 0;
            for (int i = 1; i < 3; ++i)
                if (std::abs(glm::dot(incident.axes[i], outward)) >
                    std::abs(glm::dot(incident.axes[incidentAxis], outward)))
                    incidentAxis = i;
            const glm::vec3 faceCenter = incident.center - incident.axes[incidentAxis] *
                incident.halfSize[incidentAxis] * (glm::dot(incident.axes[incidentAxis], outward) >= 0.0f ? 1.0f : -1.0f);
            const int u = (incidentAxis + 1) % 3, v = (incidentAxis + 2) % 3;
            const glm::vec3 du = incident.axes[u] * incident.halfSize[u];
            const glm::vec3 dv = incident.axes[v] * incident.halfSize[v];
            std::array<glm::vec3, 16> polygon{}, clipped{};
            polygon[0] = faceCenter - du - dv;
            polygon[1] = faceCenter + du - dv;
            polygon[2] = faceCenter + du + dv;
            polygon[3] = faceCenter - du + dv;
            std::size_t count = 4;
            for (int axis = 0; axis < 3; ++axis) {
                if (axis == referenceAxis) continue;
                for (float sign : {-1.0f, 1.0f}) {
                    const glm::vec3 planeNormal = sign * reference.axes[axis];
                    const float planeOffset = glm::dot(planeNormal, reference.center) + reference.halfSize[axis];
                    std::size_t nextCount = 0;
                    for (std::size_t i = 0; i < count; ++i) {
                        const glm::vec3 current = polygon[i], previous = polygon[(i + count - 1) % count];
                        const float currentDistance = glm::dot(planeNormal, current) - planeOffset;
                        const float previousDistance = glm::dot(planeNormal, previous) - planeOffset;
                        if ((currentDistance <= 0.0f) != (previousDistance <= 0.0f))
                            clipped[nextCount++] = previous + (current - previous) *
                                (previousDistance / (previousDistance - currentDistance));
                        if (currentDistance <= 0.0f) clipped[nextCount++] = current;
                    }
                    polygon = clipped;
                    count = nextCount;
                }
            }
            const float faceOffset = glm::dot(outward, reference.center) + reference.halfSize[referenceAxis];
            for (std::size_t i = 0; i < count; ++i) {
                const float separation = glm::dot(outward, polygon[i]) - faceOffset;
                if (separation <= 1e-4f)
                    manifold.add(polygon[i] - outward * separation * 0.5f);
            }
            // Use up to four well-spread points rather than the first four vertices.
            if (manifold.count > 4) {
                std::array<glm::vec3, 4> selected{};
                selected[0] = manifold.points[0];
                for (std::size_t i = 1; i < selected.size(); ++i) {
                    float bestDistance = -1.0f;
                    for (std::size_t j = 0; j < manifold.count; ++j) {
                        float distance = std::numeric_limits<float>::max();
                        for (std::size_t k = 0; k < i; ++k)
                            distance = std::min(distance, glm::length2(manifold.points[j] - selected[k]));
                        if (distance > bestDistance) {
                            bestDistance = distance;
                            selected[i] = manifold.points[j];
                        }
                    }
                }
                std::copy(selected.begin(), selected.end(), manifold.points.begin());
                manifold.count = selected.size();
            }
            return manifold.count != 0;
        }

        bool collide(const Collider &a, const PFrame &poseA, const Collider &b,
                     const PFrame &poseB, Manifold &manifold) {
            return std::visit([&](const auto &shapeA, const auto &shapeB) {
                using A = std::decay_t<decltype(shapeA)>;
                using B = std::decay_t<decltype(shapeB)>;
                if constexpr (std::is_same_v<A, Shapes::Sphere> && std::is_same_v<B, Shapes::Sphere>) {
                    return collideRoundShapes(poseA.position, shapeA.radius, poseB.position, shapeB.radius, manifold);
                } else if constexpr (std::is_same_v<A, Shapes::Sphere> && std::is_same_v<B, Shapes::Box>) {
                    return collideSphereBox(poseA.position, shapeA.radius, worldBox(shapeB, poseB), manifold);
                } else if constexpr (std::is_same_v<A, Shapes::Box> && std::is_same_v<B, Shapes::Sphere>) {
                    const bool hit = collideSphereBox(poseB.position, shapeB.radius, worldBox(shapeA, poseA), manifold);
                    manifold.normal = -manifold.normal;
                    return hit;
                } else if constexpr (std::is_same_v<A, Shapes::Box> && std::is_same_v<B, Shapes::Box>) {
                    return collideBoxes(worldBox(shapeA, poseA), worldBox(shapeB, poseB), manifold);
                } else if constexpr (std::is_same_v<A, Shapes::Sphere> && std::is_same_v<B, Shapes::Capsule>) {
                    const WorldCapsule capsule = worldCapsule(shapeB, poseB);
                    const glm::vec3 closest = closestPointOnSegment(capsule.start, capsule.end, poseA.position);
                    return collideRoundShapes(poseA.position, shapeA.radius, closest, capsule.radius, manifold);
                } else if constexpr (std::is_same_v<A, Shapes::Capsule> && std::is_same_v<B, Shapes::Sphere>) {
                    const WorldCapsule capsule = worldCapsule(shapeA, poseA);
                    const glm::vec3 closest = closestPointOnSegment(capsule.start, capsule.end, poseB.position);
                    return collideRoundShapes(closest, capsule.radius, poseB.position, shapeB.radius, manifold);
                } else if constexpr (std::is_same_v<A, Shapes::Capsule> && std::is_same_v<B, Shapes::Capsule>) {
                    const WorldCapsule capsuleA = worldCapsule(shapeA, poseA);
                    const WorldCapsule capsuleB = worldCapsule(shapeB, poseB);
                    glm::vec3 pointA, pointB;
                    closestPointsOnSegments(capsuleA.start, capsuleA.end, capsuleB.start, capsuleB.end, pointA, pointB);
                    return collideRoundShapes(pointA, capsuleA.radius, pointB, capsuleB.radius, manifold);
                } else if constexpr (std::is_same_v<A, Shapes::Capsule> && std::is_same_v<B, Shapes::Box>) {
                    return collideCapsuleBox(worldCapsule(shapeA, poseA), worldBox(shapeB, poseB), manifold);
                } else if constexpr (std::is_same_v<A, Shapes::Box> && std::is_same_v<B, Shapes::Capsule>) {
                    const bool hit = collideCapsuleBox(worldCapsule(shapeB, poseB), worldBox(shapeA, poseA), manifold);
                    manifold.normal = -manifold.normal;
                    return hit;
                } else {
                    ShapeContact contact;
                    // Keep the hull first for mixed pairs so simplex degeneracies
                    // resolve identically regardless of the input ordering.
                    if constexpr (std::is_same_v<B, Shapes::ConvexHull> &&
                                  !std::is_same_v<A, Shapes::ConvexHull>) {
                        if (!convexContact(b.geometry, poseB, a.geometry, poseA, contact))
                            return false;
                        contact.normal = -contact.normal;
                    } else {
                        if (!convexContact(a.geometry, poseA, b.geometry, poseB, contact))
                            return false;
                    }
                    manifold.normal = contact.normal;
                    manifold.penetration = contact.penetration;
                    manifold.add(contact.point);
                    return true;
                }
            }, a.geometry, b.geometry);
        }
    }

    bool intersect(const Collider &a, const PFrame &poseA, const Collider &b,
                   const PFrame &poseB, ShapeContact &contact) {
        Manifold manifold;
        if (!overlaps(bounds(a, poseA), bounds(b, poseB)) ||
            !collide(a, compose(poseA, a.localPose), b, compose(poseB, b.localPose), manifold))
            return false;
        contact = {manifold.normal, manifold.penetration, manifold.points.front()};
        return true;
    }

    void contacts(RigidBody &a, RigidBody &b, std::vector<Contact> &output,
                  std::span<const Aabb> boundsA, std::span<const Aabb> boundsB) {
        if (a.mode != BodyMode::Dynamic && b.mode != BodyMode::Dynamic)
            return;

        for (std::size_t indexA = 0; indexA < a.colliders.size(); ++indexA) {
            const Collider &colliderA = a.colliders[indexA];
            for (std::size_t indexB = 0; indexB < b.colliders.size(); ++indexB) {
                const Collider &colliderB = b.colliders[indexB];
                const bool filtered = !filtersCollide(colliderA.filter, colliderB.filter);
                if (filtered || colliderA.filter.sensor || colliderB.filter.sensor ||
                    !overlaps(boundsA.empty() ? bounds(colliderA, a.worldPose) : boundsA[indexA],
                              boundsB.empty() ? bounds(colliderB, b.worldPose) : boundsB[indexB]))
                    continue;

                Manifold manifold;
                const PFrame poseA = compose(a.worldPose, colliderA.localPose);
                const PFrame poseB = compose(b.worldPose, colliderB.localPose);
                if (!collide(colliderA, poseA, colliderB, poseB, manifold))
                    continue;

                const float friction = std::sqrt(colliderA.material.friction * colliderB.material.friction);
                const float restitution = std::max(colliderA.material.restitution, colliderB.material.restitution);
                for (std::size_t pointIndex = 0; pointIndex < manifold.count; ++pointIndex) {
                    const glm::vec3 point = manifold.points[pointIndex];
                    output.push_back({&a, &b, point, manifold.normal, manifold.penetration,
                                      friction, restitution, 0.0f, {}, indexA, indexB});
                }
            }
        }
    }
}
