#ifndef YORK_RENDER_PIPELINE_HXX
#define YORK_RENDER_PIPELINE_HXX

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <vector>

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
        // The opaque pipeline without the alpha cut-out, for draws that have no
        // holes: hidden surfaces then cost nothing on a tile-based GPU.
        [[nodiscard]] inline const vk::raii::Pipeline &getSolidPipeline() const
            { return solidPipeline_; }
        // The scene's vertex program with no shading, for the opaque pass:
        // draws the depth of everything solid first, so that afterwards only
        // the surfaces in sight are shaded. Null when the scene program is not
        // the engine's own, whose depth is the same both times.
        [[nodiscard]] vk::Pipeline getDepthFirstPipeline() const { return *depthFirstPipeline_; }
        // The same cut down to one kind of material: standard.frag holds every
        // kind (ground, skin, leaves, relief), and what a pixel does not use
        // still costs it registers, most of all on integrated GPUs. Built in
        // the background the first time it is asked for; until it is ready
        // the general one is returned, which draws the same picture.
        struct SolidVariant {
            uint32_t kind{0};   // FragmentMaterialParams::unlit, 0..4
            uint32_t maps{31};  // bit per material map it has
            bool relief{true};  // parallax
            bool marked{true};  // carries stains or wounds
            bool lite{false};   // single shadow lookups, no parallax (the Low preset)
            bool cut{false};    // may have holes (alpha cut-out, HideUnder)
            bool blended{false}; // glass, decals
            // Nobody reads the ambient and surface targets this frame (no
            // ambient occlusion, no reflections): they are left alone.
            bool colourOnly{false};
        };
        [[nodiscard]] vk::Pipeline getMaterialPipeline(const SolidVariant &variant) const;
        [[nodiscard]] inline const vk::raii::Pipeline &getTransparentPipeline() const
            { return transparentPipeline_; }
        [[nodiscard]] inline const vk::raii::PipelineLayout &getPipelineLayout() const
            { return pipelineLayout_; }
        // The window/output format: what tonemapping, screen effects and the
        // UI write.
        [[nodiscard]] inline vk::Format getColorFormat() const
            { return colorFormat_; }
        // A pass with only a depth attachment. It names one colour attachment
        // that is not there (no view, format undefined; its pipelines too):
        // Intel's Windows driver (31.0.101.2137, UHD 630) crashes in the next
        // colour pass after one with none at all.
        [[nodiscard]] static vk::RenderingInfo depthOnlyRendering(vk::Rect2D area,
                                                                  const vk::RenderingAttachmentInfo &depth);
        // Linear HDR radiance the scene programs render into, before
        // exposure and tonemapping.
        static constexpr vk::Format kSceneColorFormat = vk::Format::eR16G16B16A16Sfloat;
        // The opaque scene pass's second target: its ambient (image) light.
        static constexpr vk::Format kAmbientFormat = vk::Format::eB10G11R11UfloatPack32;
        // Its third: the surface as reflections see it. rg: the world normal
        // (octahedral), b: roughness, a: how much of the image light that
        // pixel reflects (0 where screen-space reflections stay off).
        static constexpr vk::Format kSurfaceFormat = vk::Format::eR16G16B16A16Sfloat;
        // Colour targets of the opaque scene pass.
        static constexpr uint32_t kOpaqueTargets = 3;
        // Screen motion of the parts that move by themselves (uv).
        static constexpr vk::Format kVelocityFormat = vk::Format::eR16G16Sfloat;
        // Every shader the engine itself loads, by file name: what a packed
        // game must carry and what initialize() compiles besides the program.
        [[nodiscard]] static std::span<const ShaderMeta> engineShaders();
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
        // Set 2 of the lit programs: the part's stain atlas (StainAtlases,
        // stain.glsl), binding 0 colour and coverage, binding 1 wetness.
        [[nodiscard]] inline const vk::raii::DescriptorSetLayout &getStainDescriptorSetLayout() const
            { return stainDescriptorSetLayout_; }
        // Built-in depth-only program used to render the light-space shadow map.
        // Draws kVelocityFormat over the finished depth (velocity.vert):
        // vertex binding 0 this frame's vertices, 1 last frame's.
        [[nodiscard]] inline const vk::raii::Pipeline &getVelocityPipeline() const
            { return velocityPipeline_; }
        [[nodiscard]] inline const vk::raii::PipelineLayout &getVelocityPipelineLayout() const
            { return velocityPipelineLayout_; }
        [[nodiscard]] inline const vk::raii::Pipeline &getShadowPipeline() const
            { return shadowPipeline_; }
        // Casters without holes: no fragment shader and no material.
        [[nodiscard]] inline const vk::raii::Pipeline &getSolidShadowPipeline() const
            { return solidShadowPipeline_; }
        // Instanced opaque/masked and shadow programs (InstanceBatch).
        [[nodiscard]] inline const vk::raii::Pipeline &getInstancedPipeline() const
            { return instancedPipeline_; }
        [[nodiscard]] inline const vk::raii::Pipeline &getInstancedShadowPipeline() const
            { return instancedShadowPipeline_; }
        // The lean grass/foliage fragment variant of the instanced pipeline.
        [[nodiscard]] inline const vk::raii::Pipeline &getGrassPipeline(bool opaque) const
            { return opaque ? opaqueGrassPipeline_ : grassPipeline_; }
        // Transform-instanced vegetation (far trees) shaded by the lean
        // grass.frag instead of the hero standard.frag.
        [[nodiscard]] inline const vk::raii::Pipeline &getFoliagePipeline() const
            { return foliagePipeline_; }
        // Grass clumps into a shadow cascade (shadow layout).
        [[nodiscard]] inline const vk::raii::Pipeline &getGrassShadowPipeline(bool opaque) const
            { return opaque ? opaqueGrassShadowPipeline_ : grassShadowPipeline_; }
        [[nodiscard]] inline const vk::raii::PipelineLayout &getShadowPipelineLayout() const
            { return shadowPipelineLayout_; }
        // A compiled engine shader by file name ("vignette.frag"), for passes
        // that build their own pipelines. Valid after initialize().
        [[nodiscard]] vk::ShaderModule shaderModule(std::string_view name) const;
        // Optional shaders (the UI overlay's) may be missing from an older
        // packed game; passes check before asking for the module.
        [[nodiscard]] bool hasShader(std::string_view name) const;

        // Replaces the default lit program ("standard"). Must be called before
        // initialize(); registering a new program never requires editing
        // Renderer or RenderPipeline internals.
        void setProgram(const ShaderProgramSpec &spec);
        // Explicit resource location, supplied by a standalone host before initialization.
        void setShaderDirectory(std::filesystem::path directory);
        // Packed game: provides compiled SPIR-V by shader file name
        // ("standard.vert"), replacing the GLSL read-and-compile path.
        void setShaderProvider(std::function<std::optional<std::vector<uint32_t>>(std::string_view)> provider) {
            shaderProvider_ = std::move(provider);
        }
        // What the pipeline loads shaders from, for anything that builds its
        // own (a compute::Context): the packed game's SPIR-V or the directory.
        [[nodiscard]] const std::function<std::optional<std::vector<uint32_t>>(std::string_view)> &
        shaderProvider() const noexcept { return shaderProvider_; }
        [[nodiscard]] const std::filesystem::path &shaderDirectory() const noexcept { return shaderDirectory_; }
        // Picks the colour and depth formats (cheap). initialize() does it too, so
        // calling this first only lets the swapchain exist before the slow part.
        void prepareFormats();
        void initialize();

    private:
        bool formatsPrepared_{false};
        void selectColorFormat();
        void selectDepthFormat();
        void createShaderModules();
        void createPipelineLayout();
        void createGraphicsPipeline(bool alphaBlend);
        void createShadowPipeline();
        void createVelocityPipeline();
        [[nodiscard]] vk::raii::Pipeline buildGraphicsPipeline(
            const ShaderProgramSpec &spec,
            const vk::PipelineLayout &layout,
            bool alphaBlend, const SolidVariant *solid = nullptr) const;
        void buildVariants();
        void createDescriptorSetLayout();

        bool didCompileShader(std::string_view name);

        Device &device_;
        vk::Format colorFormat_{};
        vk::Format depthFormat_{};
        std::vector<CompiledShader> shaders_;
        vk::raii::DescriptorSetLayout descriptorSetLayout_{nullptr};
        vk::raii::DescriptorSetLayout materialDescriptorSetLayout_{nullptr};
        vk::raii::DescriptorSetLayout stainDescriptorSetLayout_{nullptr};
        // Set 3: WoundAtlases.
        vk::raii::DescriptorSetLayout woundDescriptorSetLayout_{nullptr};
        vk::raii::PipelineLayout pipelineLayout_{nullptr};
        vk::raii::PipelineLayout shadowPipelineLayout_{nullptr};
        types::UniformRegistry &uniformRegistry_;
        // we only need the ub metas chud
        vk::raii::Pipeline pipeline_{nullptr};
        vk::raii::Pipeline solidPipeline_{nullptr};
        vk::raii::Pipeline depthFirstPipeline_{nullptr};
        // One slot per possible SolidVariant.
        static constexpr std::size_t kVariants = 16384;
        mutable std::array<std::atomic<VkPipeline>, kVariants> variants_{};
        mutable std::array<std::atomic<bool>, kVariants> variantWanted_{};
        std::vector<vk::raii::Pipeline> builtVariants_;
        mutable std::deque<uint32_t> variantQueue_;
        mutable std::mutex variantMutex_;
        mutable std::condition_variable variantReady_;
        bool variantStop_{false};
        std::thread variantThread_;
        vk::raii::Pipeline transparentPipeline_{nullptr};
        vk::raii::Pipeline shadowPipeline_{nullptr};
        vk::raii::Pipeline solidShadowPipeline_{nullptr};
        vk::raii::PipelineLayout velocityPipelineLayout_{nullptr};
        vk::raii::Pipeline velocityPipeline_{nullptr};
        vk::raii::Pipeline instancedPipeline_{nullptr};
        vk::raii::Pipeline grassPipeline_{nullptr};
        vk::raii::Pipeline opaqueGrassPipeline_{nullptr};
        vk::raii::Pipeline opaqueGrassShadowPipeline_{nullptr};
        vk::raii::Pipeline foliagePipeline_{nullptr};
        vk::raii::Pipeline grassShadowPipeline_{nullptr};
        vk::raii::Pipeline instancedShadowPipeline_{nullptr};
        std::vector<ShaderMeta> shaderMetas_;
        ShaderProgramSpec programSpec_{};
        std::filesystem::path shaderDirectory_;
        std::function<std::optional<std::vector<uint32_t>>(std::string_view)> shaderProvider_;
    };
}
#endif //YORK_RENDER_PIPELINE_HXX
