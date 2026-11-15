#ifndef YORK_RENDER_PIPELINE_HXX
#define YORK_RENDER_PIPELINE_HXX

#include <filesystem>

#include "device.hxx"
#include "shader.hxx"
#include "shader_program.hxx"
#include "types/uniform_buffer.hxx"

namespace york::render {
    class RenderPipeline {
    public:
        explicit RenderPipeline(Device &device,
            types::UniformRegistry &uniformRegistry);
        ~RenderPipeline();

        RenderPipeline(const RenderPipeline &) = delete;
        RenderPipeline &operator=(const RenderPipeline &) = delete;

        [[nodiscard]] inline const vk::raii::Pipeline &getPipeline() const
            { return pipeline_; }
        [[nodiscard]] inline const vk::raii::Pipeline &getTransparentPipeline() const
            { return transparentPipeline_; }
        [[nodiscard]] inline const vk::raii::PipelineLayout &getPipelineLayout() const
            { return pipelineLayout_; }
        [[nodiscard]] inline vk::Format getColorFormat() const
            { return colorFormat_; }
        [[nodiscard]] inline vk::Format getDepthFormat() const
            { return depthFormat_; }
        [[nodiscard]] inline const std::vector<ShaderMeta> &getShaders() const
            { return shaderMetas_; }
        // Set 0: the engine frame set. binding 0 = FrameUniforms UBO (vertex
        // and fragment), binding 1 = the sampled shadow depth map (fragment).
        [[nodiscard]] inline const vk::raii::DescriptorSetLayout &getDescriptorSetLayout() const
            { return descriptorSetLayout_; }
        // Set 1 is a fixed material contract: bindings 0-4 are base color,
        // metallic-roughness, normal, occlusion, and emissive; binding 5 is
        // the std140 material parameter block.
        [[nodiscard]] inline const vk::raii::DescriptorSetLayout &getMaterialDescriptorSetLayout() const
            { return materialDescriptorSetLayout_; }
        // Built-in depth-only program used to render the light-space shadow map.
        [[nodiscard]] inline const vk::raii::Pipeline &getShadowPipeline() const
            { return shadowPipeline_; }
        [[nodiscard]] inline const vk::raii::PipelineLayout &getShadowPipelineLayout() const
            { return shadowPipelineLayout_; }

        // Replaces the default lit program ("standard"). Must be called before
        // initialize(); registering a new program never requires editing
        // Renderer or RenderPipeline internals.
        void setProgram(const ShaderProgramSpec &spec);
        // Explicit resource location, supplied by a standalone host before initialization.
        void setShaderDirectory(std::filesystem::path directory);
        void initialize();

    private:
        void selectColorFormat();
        void selectDepthFormat();
        void createShaderModules();
        void createPipelineLayout();
        void createGraphicsPipeline(bool alphaBlend);
        void createShadowPipeline();
        [[nodiscard]] vk::raii::Pipeline buildGraphicsPipeline(
            const ShaderProgramSpec &spec,
            const vk::PipelineLayout &layout,
            bool alphaBlend);
        void createDescriptorSetLayout();

        bool didCompileShader(std::string_view name);

        Device &device_;
        vk::Format colorFormat_{};
        vk::Format depthFormat_{};
        std::vector<CompiledShader> shaders_;
        vk::raii::DescriptorSetLayout descriptorSetLayout_{nullptr};
        vk::raii::DescriptorSetLayout materialDescriptorSetLayout_{nullptr};
        vk::raii::PipelineLayout pipelineLayout_{nullptr};
        vk::raii::PipelineLayout shadowPipelineLayout_{nullptr};
        types::UniformRegistry &uniformRegistry_;
        // we only need the ub metas chud
        vk::raii::Pipeline pipeline_{nullptr};
        vk::raii::Pipeline transparentPipeline_{nullptr};
        vk::raii::Pipeline shadowPipeline_{nullptr};
        std::vector<ShaderMeta> shaderMetas_;
        ShaderProgramSpec programSpec_{};
        std::filesystem::path shaderDirectory_;
    };
}
#endif //YORK_RENDER_PIPELINE_HXX
