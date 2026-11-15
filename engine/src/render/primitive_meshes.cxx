#include "engine/render/primitive_meshes.hxx"

#include <cmath>
#include <cstdint>

#include <glm/gtc/constants.hpp>
#include <glm/glm.hpp>

#include "types/vertex.hxx"

namespace york::engine::detail {
    namespace {
        types::Vertex makeVertex(
            const glm::vec3 position,
            const glm::vec3 normal,
            const glm::vec2 uv,
            const glm::vec4 tangent = {1.0f, 0.0f, 0.0f, 1.0f}) {
            return {position, normal, uv, tangent};
        }

        void setSinglePrimitive(types::MeshData &mesh) {
            mesh.primitives = {{
                .firstIndex = 0,
                .indexCount = static_cast<uint32_t>(mesh.indices.size()),
            }};
        }

        types::MeshData makeBox() {
            constexpr glm::vec3 faceNormals[] = {
                { 1.0f, 0.0f, 0.0f}, {-1.0f, 0.0f, 0.0f},
                { 0.0f, 1.0f, 0.0f}, { 0.0f,-1.0f, 0.0f},
                { 0.0f, 0.0f, 1.0f}, { 0.0f, 0.0f,-1.0f},
            };
            constexpr float halfExtent = 0.5f;
            types::MeshData mesh;
            mesh.vertices.reserve(24);
            mesh.indices.reserve(36);
            for (const glm::vec3 normal : faceNormals) {
                glm::vec3 u{};
                glm::vec3 v{};
                if (normal.x != 0.0f) {
                    u = {0.0f, 0.0f, -normal.x};
                    v = {0.0f, 1.0f, 0.0f};
                } else if (normal.y != 0.0f) {
                    u = {1.0f, 0.0f, 0.0f};
                    v = {0.0f, 0.0f, normal.y};
                } else {
                    u = {normal.z, 0.0f, 0.0f};
                    v = {0.0f, 1.0f, 0.0f};
                }
                const uint32_t first = static_cast<uint32_t>(mesh.vertices.size());
                const glm::vec4 tangent{u, 1.0f};
                mesh.vertices.push_back(makeVertex((u - v + normal) * halfExtent,
                                                   normal, {0.0f, 0.0f}, tangent));
                mesh.vertices.push_back(makeVertex((u + v + normal) * halfExtent,
                                                   normal, {1.0f, 0.0f}, tangent));
                mesh.vertices.push_back(makeVertex((-u + v + normal) * halfExtent,
                                                   normal, {1.0f, 1.0f}, tangent));
                mesh.vertices.push_back(makeVertex((-u - v + normal) * halfExtent,
                                                   normal, {0.0f, 1.0f}, tangent));
                mesh.indices.insert(mesh.indices.end(),
                    {first, first + 1, first + 2, first + 2, first + 3, first});
            }
            setSinglePrimitive(mesh);
            return mesh;
        }

        types::MeshData makeCylinder() {
            constexpr uint32_t segments = 32;
            constexpr float radius = 0.5f;
            constexpr float halfHeight = 0.5f;
            types::MeshData mesh;
            mesh.vertices.reserve((segments + 1) * 2 + (segments + 2) * 2);
            mesh.indices.reserve(segments * 12);

            for (uint32_t segment = 0; segment <= segments; ++segment) {
                const float u = static_cast<float>(segment) / static_cast<float>(segments);
                const float angle = u * glm::two_pi<float>();
                const float x = std::cos(angle);
                const float z = std::sin(angle);
                const glm::vec3 normal{x, 0.0f, z};
                const glm::vec4 tangent{-z, 0.0f, x, 1.0f};
                mesh.vertices.push_back(makeVertex(
                    {radius * x, -halfHeight, radius * z}, normal, {u, 0.0f}, tangent));
                mesh.vertices.push_back(makeVertex(
                    {radius * x, halfHeight, radius * z}, normal, {u, 1.0f}, tangent));
            }
            for (uint32_t segment = 0; segment < segments; ++segment) {
                const uint32_t bottom = segment * 2;
                const uint32_t top = bottom + 1;
                const uint32_t nextBottom = bottom + 2;
                const uint32_t nextTop = bottom + 3;
                mesh.indices.insert(mesh.indices.end(),
                    {bottom, top, nextBottom, nextBottom, top, nextTop});
            }

            const auto appendCap = [&](const float y, const float normalY, const bool top) {
                const uint32_t center = static_cast<uint32_t>(mesh.vertices.size());
                const glm::vec3 normal{0.0f, normalY, 0.0f};
                mesh.vertices.push_back(makeVertex(
                    {0.0f, y, 0.0f}, normal, {0.5f, 0.5f}));
                for (uint32_t segment = 0; segment <= segments; ++segment) {
                    const float angle = static_cast<float>(segment) /
                        static_cast<float>(segments) * glm::two_pi<float>();
                    const float x = std::cos(angle);
                    const float z = std::sin(angle);
                    mesh.vertices.push_back(makeVertex(
                        {radius * x, y, radius * z}, normal,
                        {0.5f + 0.5f * x, 0.5f + 0.5f * z}));
                }
                for (uint32_t segment = 0; segment < segments; ++segment) {
                    const uint32_t current = center + 1 + segment;
                    const uint32_t next = current + 1;
                    if (top)
                        mesh.indices.insert(mesh.indices.end(), {center, next, current});
                    else
                        mesh.indices.insert(mesh.indices.end(), {center, current, next});
                }
            };
            appendCap(halfHeight, 1.0f, true);
            appendCap(-halfHeight, -1.0f, false);
            setSinglePrimitive(mesh);
            return mesh;
        }

        types::MeshData makeBall() {
            constexpr int stacks = 20;
            constexpr int slices = 32;
            constexpr float radius = 0.5f;
            types::MeshData mesh;
            mesh.vertices.reserve(static_cast<size_t>((stacks + 1) * (slices + 1)));
            for (int stack = 0; stack <= stacks; ++stack) {
                const float v = static_cast<float>(stack) / static_cast<float>(stacks);
                const float phi = v * glm::pi<float>();
                const float y = std::cos(phi);
                const float ringRadius = std::sin(phi);
                for (int slice = 0; slice <= slices; ++slice) {
                    const float u = static_cast<float>(slice) / static_cast<float>(slices);
                    const float theta = u * glm::two_pi<float>();
                    const glm::vec3 normal{
                        ringRadius * std::cos(theta),
                        y,
                        ringRadius * std::sin(theta),
                    };
                    const glm::vec4 tangent{
                        -std::sin(theta), 0.0f, std::cos(theta), 1.0f};
                    mesh.vertices.push_back(makeVertex(
                        radius * normal, normal, {u, 1.0f - v}, tangent));
                }
            }
            for (int stack = 0; stack < stacks; ++stack) {
                for (int slice = 0; slice < slices; ++slice) {
                    const uint32_t row = static_cast<uint32_t>(slices + 1);
                    const uint32_t a = static_cast<uint32_t>(stack) * row +
                        static_cast<uint32_t>(slice);
                    const uint32_t b = a + row;
                    mesh.indices.insert(mesh.indices.end(),
                        {a, b, a + 1, a + 1, b, b + 1});
                }
            }
            setSinglePrimitive(mesh);
            return mesh;
        }
    }

    types::MeshData makeCapsule() {
        // Unit capsule: radius 0.5, cylinder segment 1.0, total height 2.0.
        // The Part size scales X/Z by the diameter and Y by the segment length,
        // so physics and rendering agree that the caps extend one radius beyond
        // either end of the authored Y size.
        constexpr uint32_t segments = 32;
        constexpr uint32_t capStacks = 8;
        constexpr float radius = 0.5f;
        constexpr float halfSegment = 0.5f;
        constexpr float totalHeight = 2.0f * (halfSegment + radius);

        struct Ring {
            float y{};
            float radius{};
            float normalY{};
        };

        std::vector<Ring> rings;
        rings.reserve(capStacks * 2 + 2);
        // Bottom hemisphere: pole to equator around the lower cylinder end.
        for (uint32_t stack = 0; stack <= capStacks; ++stack) {
            const float t = static_cast<float>(stack) / static_cast<float>(capStacks);
            const float phi = -glm::half_pi<float>() + t * glm::half_pi<float>();
            rings.push_back({-halfSegment + radius * std::sin(phi),
                             radius * std::cos(phi), std::sin(phi)});
        }
        // Top cylinder end doubles as the start of the upper hemisphere.
        rings.push_back({halfSegment, radius, 0.0f});
        for (uint32_t stack = 1; stack <= capStacks; ++stack) {
            const float t = static_cast<float>(stack) / static_cast<float>(capStacks);
            const float phi = t * glm::half_pi<float>();
            rings.push_back({halfSegment + radius * std::sin(phi),
                             radius * std::cos(phi), std::sin(phi)});
        }

        types::MeshData mesh;
        mesh.vertices.reserve(rings.size() * (segments + 1));
        mesh.indices.reserve((rings.size() - 1) * segments * 6);
        for (const Ring &ring : rings) {
            // The horizontal scale of the normal follows from the ring's
            // hemisphere angle; cylinder rings have normalY == 0.
            const float horizontal = std::sqrt(std::max(0.0f, 1.0f - ring.normalY * ring.normalY));
            const float v = (ring.y + totalHeight * 0.5f) / totalHeight;
            for (uint32_t segment = 0; segment <= segments; ++segment) {
                const float u = static_cast<float>(segment) / static_cast<float>(segments);
                const float angle = u * glm::two_pi<float>();
                const float x = std::cos(angle);
                const float z = std::sin(angle);
                const glm::vec3 normal{horizontal * x, ring.normalY, horizontal * z};
                const glm::vec4 tangent{-z, 0.0f, x, 1.0f};
                mesh.vertices.push_back(makeVertex(
                    {ring.radius * x, ring.y, ring.radius * z}, normal, {u, v}, tangent));
            }
        }
        for (size_t ring = 0; ring + 1 < rings.size(); ++ring) {
            const uint32_t row = segments + 1;
            for (uint32_t segment = 0; segment < segments; ++segment) {
                const uint32_t a = static_cast<uint32_t>(ring) * row + segment;
                const uint32_t b = a + row;
                mesh.indices.insert(mesh.indices.end(), {a, b, a + 1, a + 1, b, b + 1});
            }
        }
        setSinglePrimitive(mesh);
        return mesh;
    }

    std::array<types::MeshData, 4> makePrimitivePartMeshes() {
        return {makeBox(), makeCylinder(), makeBall(), makeCapsule()};
    }
}
