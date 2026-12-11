#ifndef YORK_VERTEX_HXX
#define YORK_VERTEX_HXX

#include <glm/glm.hpp>

namespace york::types {
    struct Vertex {
        glm::f32vec3 position;
        glm::f32vec3 normal;
        glm::f32vec2 uv;
        glm::f32vec2 uv1;
        glm::f32vec4 tangent;
        // Per-vertex surface tint, white unless painted at runtime.
        glm::f32vec4 color{1.0f};

        // Defaulted so the asset cooker can read an array back; keeps Vertex
        // trivially copyable and the same size.
        Vertex() = default;
        Vertex(glm::f32vec3 position_, glm::f32vec3 normal_, glm::f32vec2 uv_,
               glm::f32vec4 tangent_, glm::f32vec2 uv1_ = {})
            : position(position_), normal(normal_), uv(uv_), uv1(uv1_), tangent(tangent_) {};
    };

    static_assert(sizeof(Vertex) == 72);
    static_assert(offsetof(Vertex, uv1) == 32);
    static_assert(offsetof(Vertex, tangent) == 40);
}

#endif //YORK_VERTEX_HXX
