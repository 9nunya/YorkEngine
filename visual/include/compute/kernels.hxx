#ifndef YORK_COMPUTE_KERNELS_HXX
#define YORK_COMPUTE_KERNELS_HXX

#include <span>

#include "render/shader.hxx"

namespace york::compute {
    // Every compute kernel the engine ships, by file name under shaders/.
    // RenderPipeline::engineShaders() appends these, so the game builder
    // packs them as SPIR-V and ShaderCompileTest compiles each one.
    [[nodiscard]] std::span<const render::ShaderMeta> kernelShaders();
}

#endif // YORK_COMPUTE_KERNELS_HXX
