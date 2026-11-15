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
        bool depthWrite{true};
        bool depthBias{false};
        float depthBiasConstantFactor{2.0f};
        float depthBiasSlopeFactor{2.0f};
        vk::CullModeFlags cullMode{vk::CullModeFlagBits::eNone};
    };
}

#endif // YORK_SHADER_PROGRAM_HXX
