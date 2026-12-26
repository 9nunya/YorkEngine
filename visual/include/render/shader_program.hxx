#ifndef YORK_SHADER_PROGRAM_HXX
#define YORK_SHADER_PROGRAM_HXX

#include <cstdint>
#include <string>
#include <vector>

#include "vulkan_prelude.hxx"

#include "render/shader.hxx"

namespace york::render {
    enum class VertexAttributeSemantic {
        Position,
        Normal,
        Uv,
        Uv1,
        Tangent,
        Color,
    };

    struct ShaderVertexAttribute {
        VertexAttributeSemantic semantic;
        uint32_t location{};
        vk::Format format{};
        // Byte offset inside york::types::Vertex.
        uint32_t offset{};
    };

    // Declares everything the pipeline needs to build the vertex input state
    // and the graphics pipeline for one shader program, so registering a new
    // program never requires editing Renderer or RenderPipeline internals.
    // Describes a graphics program independently of pipeline construction.
    // Passes select the formats/layout and the factory derives the Vulkan
    // state from this record.
    struct ShaderProgramSpec {
        std::string name;
        std::vector<ShaderMeta> shaders;
        std::vector<ShaderVertexAttribute> vertexAttributes; // binding 0
        bool depthOnly{false};
        // Depth alone, but inside the opaque scene pass, whose colours it leaves be.
        bool depthFirst{false};
        bool depthWrite{true};
        bool depthBias{false};
        float depthBiasConstantFactor{2.0f};
        float depthBiasSlopeFactor{2.0f};
        vk::CullModeFlags cullMode{vk::CullModeFlagBits::eNone};
        // Adds binding 1: one mat4 model matrix per instance, at locations
        // 5-8 (InstanceBatch draws).
        bool instanced{false};
        // With `instanced`: binding 1 holds render::GrassClump (32 bytes) at
        // locations 5 (vec4 root + yaw), 6 (vec3 spread, height, rank) and 7
        // (uint tint) instead of a matrix.
        bool grassClumps{false};
    };
}

#endif // YORK_SHADER_PROGRAM_HXX
