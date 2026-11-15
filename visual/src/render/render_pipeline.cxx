#include "render/render_pipeline.hxx"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>

#include "render/shader.hxx"
#include "types/fragment_material_params.hxx"
#include "util/logger.hxx"

#include <stdexcept>
#include <string_view>

#include "types/vertex.hxx"
#include "util/fs.hxx"

namespace york::render {
    namespace {
        // Set 0: the engine frame set. binding 0 is the FrameUniforms UBO from
        // the uniform registry; binding 1 is the sampled shadow depth map.
        constexpr vk::DescriptorSetLayoutBinding shadowSamplerBindingInfo{
            .binding = 1,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eFragment,
        };

        // Set 1: five material maps plus the std140 material parameter block.
        constexpr std::array<vk::DescriptorSetLayoutBinding, 6> materialSamplerBindings{{
            { .binding = 0, .descriptorType = vk::DescriptorType::eCombinedImageSampler,
              .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment },
            { .binding = 1, .descriptorType = vk::DescriptorType::eCombinedImageSampler,
              .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment },
            { .binding = 2, .descriptorType = vk::DescriptorType::eCombinedImageSampler,
              .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment },
            { .binding = 3, .descriptorType = vk::DescriptorType::eCombinedImageSampler,
              .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment },
            { .binding = 4, .descriptorType = vk::DescriptorType::eCombinedImageSampler,
              .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment },
            { .binding = 5, .descriptorType = vk::DescriptorType::eUniformBuffer,
              .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment },
        }};

        vk::ShaderStageFlags stageFlagFor(const ShaderStage stage) {
            switch (stage) {
            case ShaderStage::Vertex:
                return vk::ShaderStageFlagBits::eVertex;
            case ShaderStage::Fragment:
                return vk::ShaderStageFlagBits::eFragment;
            case ShaderStage::Compute:
                return vk::ShaderStageFlagBits::eCompute;
            case ShaderStage::VertexAndFragment:
                return vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment;
            }
            return vk::ShaderStageFlagBits::eVertex;
        }

        ShaderProgramSpec defaultProgram() {
            return ShaderProgramSpec{
                .name = "standard",
                .shaders = {
                    {ShaderStage::Vertex, "standard.vert"},
                    {ShaderStage::Fragment, "standard.frag"},
                },
                .vertexAttributes = {
                    {.semantic = VertexAttributeSemantic::Position, .location = 0,
                     .format = vk::Format::eR32G32B32Sfloat,
                     .offset = offsetof(types::Vertex, position)},
                    {.semantic = VertexAttributeSemantic::Uv, .location = 1,
                     .format = vk::Format::eR32G32Sfloat,
                     .offset = offsetof(types::Vertex, uv)},
                    {.semantic = VertexAttributeSemantic::Normal, .location = 2,
                     .format = vk::Format::eR32G32B32Sfloat,
                     .offset = offsetof(types::Vertex, normal)},
                    {.semantic = VertexAttributeSemantic::Tangent, .location = 3,
                     .format = vk::Format::eR32G32B32A32Sfloat,
                     .offset = offsetof(types::Vertex, tangent)},
                    {.semantic = VertexAttributeSemantic::Uv1, .location = 4,
                     .format = vk::Format::eR32G32Sfloat,
                     .offset = offsetof(types::Vertex, uv1)},
                },
            };
        }

        // Built-in depth-only program for the light-space shadow pass. The
        // full vertex layout binds at stride sizeof(Vertex); only position is
        // consumed.
        ShaderProgramSpec shadowProgram() {
            return ShaderProgramSpec{
                .name = "shadow",
                .shaders = {
                    {ShaderStage::Vertex, "shadow.vert"},
                    {ShaderStage::Fragment, "shadow.frag"},
                },
                .vertexAttributes = {
                    {.semantic = VertexAttributeSemantic::Position, .location = 0,
                     .format = vk::Format::eR32G32B32Sfloat,
                     .offset = offsetof(types::Vertex, position)},
                    {.semantic = VertexAttributeSemantic::Uv, .location = 1,
                     .format = vk::Format::eR32G32Sfloat,
                     .offset = offsetof(types::Vertex, uv)},
                    {.semantic = VertexAttributeSemantic::Uv1, .location = 4,
                     .format = vk::Format::eR32G32Sfloat,
                     .offset = offsetof(types::Vertex, uv1)},
                },
                .depthOnly = true,
                .depthBias = true,
                .depthBiasConstantFactor = 2.0f,
                .depthBiasSlopeFactor = 2.0f,
            };
        }

        vk::PipelineVertexInputStateCreateInfo makeVertexInputState(
            const std::vector<ShaderVertexAttribute> &attributes,
            const vk::VertexInputBindingDescription &binding,
            std::vector<vk::VertexInputAttributeDescription> &outAttributes) {
            outAttributes.clear();
            outAttributes.reserve(attributes.size());
            for (const auto &attribute : attributes)
                outAttributes.push_back(vk::VertexInputAttributeDescription{
                    .location = attribute.location,
                    .binding = 0,
                    .format = attribute.format,
                    .offset = attribute.offset,
                });
            return vk::PipelineVertexInputStateCreateInfo{
                .vertexBindingDescriptionCount = 1,
                .pVertexBindingDescriptions = &binding,
                .vertexAttributeDescriptionCount = static_cast<uint32_t>(outAttributes.size()),
                .pVertexAttributeDescriptions = outAttributes.data(),
            };
        }
    }

    RenderPipeline::RenderPipeline(Device &device,
        types::UniformRegistry &uniformRegistry)
        : device_{device}, uniformRegistry_{uniformRegistry}, programSpec_{defaultProgram()} {}

    RenderPipeline::~RenderPipeline() = default;

    void RenderPipeline::setProgram(const ShaderProgramSpec &spec) {
        if (spec.name.empty())
            throw std::invalid_argument("forward shader program needs a name");
        bool hasVertex = false;
        bool hasFragment = false;
        for (const auto &shader : spec.shaders) {
            hasVertex |= shader.stage == ShaderStage::Vertex;
            hasFragment |= shader.stage == ShaderStage::Fragment;
            if (shader.stage != ShaderStage::Vertex && shader.stage != ShaderStage::Fragment)
                throw std::invalid_argument("forward graphics programs support vertex and fragment stages only");
        }
        if (!hasVertex || !hasFragment || spec.depthOnly)
            throw std::invalid_argument("forward shader program requires vertex and fragment stages and a color target");
        programSpec_ = spec;
    }

    void RenderPipeline::setShaderDirectory(std::filesystem::path directory) {
        if (directory.empty()) throw std::invalid_argument("shader directory must not be empty");
        shaderDirectory_ = std::move(directory);
    }

    void RenderPipeline::initialize() {
        selectColorFormat();
        selectDepthFormat();
        createShaderModules();
        // createRenderPass(); fuck render passes bro
        createDescriptorSetLayout();
        createPipelineLayout();
        createShadowPipeline();
        createGraphicsPipeline(false);
        createGraphicsPipeline(true);
    }

    bool RenderPipeline::didCompileShader(std::string_view name) {
        return std::ranges::any_of(shaders_.begin(), shaders_.end(), [&name](const auto &shader) {
            return shader.meta.name == name;
        });
    }

    void RenderPipeline::selectColorFormat() {
        const auto formats = device_.getPhysicalDevice().getSurfaceFormatsKHR(device_.getSurface());
        if (formats.empty())
            throw std::runtime_error("No surface formats are available for the render pipeline");

        const auto preferredFormat = std::ranges::find_if(formats, [](const auto &format) {
            return (format.format == vk::Format::eB8G8R8A8Srgb ||
                    format.format == vk::Format::eR8G8B8A8Srgb) &&
                   format.colorSpace == vk::ColorSpaceKHR::eSrgbNonlinear;
        });
        colorFormat_ = preferredFormat != formats.end() ? preferredFormat->format : formats.front().format;
        LOG_INFO("selected render pipeline colour format: {}", vk::to_string(colorFormat_));
    }

    void RenderPipeline::selectDepthFormat() {
        if (depthFormat_ != vk::Format::eUndefined)
            return;

        // 32-bit depth first, falling back to packed depth-stencil layouts.
        // The first candidate the device supports as a depth-stencil
        // attachment wins, deterministically.
        constexpr vk::Format depthCandidates[]{
            vk::Format::eD32Sfloat,
            vk::Format::eD32SfloatS8Uint,
            vk::Format::eD24UnormS8Uint,
        };
        constexpr vk::FormatFeatureFlags requiredFeatures =
            vk::FormatFeatureFlagBits::eDepthStencilAttachment |
            vk::FormatFeatureFlagBits::eSampledImage;
        depthFormat_ = vk::Format::eUndefined;
        for (const vk::Format candidate : depthCandidates) {
            const vk::FormatProperties properties =
                device_.getPhysicalDevice().getFormatProperties(candidate);
            if ((properties.optimalTilingFeatures & requiredFeatures) == requiredFeatures) {
                depthFormat_ = candidate;
                break;
            }
        }
        if (depthFormat_ == vk::Format::eUndefined)
            throw std::runtime_error("no depth format supports both attachments and shadow sampling");
        LOG_INFO("selected render pipeline depth format: {}", vk::to_string(depthFormat_));
    }

    void RenderPipeline::createShaderModules() {
        std::vector<ShaderMeta> metas = programSpec_.shaders;
        for (const auto &shadowShader : shadowProgram().shaders)
            if (std::ranges::none_of(metas, [&](const ShaderMeta &meta) { return meta.name == shadowShader.name; }))
                metas.push_back(shadowShader);

        std::vector<CompiledShader> compiled{};

        const auto root = !shaderDirectory_.empty() ? shaderDirectory_ :
#if defined(YORK_SOURCE_ROOT)
            std::filesystem::path{YORK_SOURCE_ROOT} / "shaders";
#else
            std::filesystem::current_path() / "shaders";
#endif
        const ShaderCompiler compiler;

        for (const auto &shader : metas) {
            // dont compile shaders we already compiled
            if (didCompileShader(shader.name)) continue;

            // compiling ritual bruh
            std::string shaderSource;
            try {
                shaderSource = util::fs::read_file_string(root / shader.name);
            } catch (const std::runtime_error &error) {
                throw std::runtime_error(
                    "could not load required shader '" + std::string{shader.name} +
                    "' from '" + (root / shader.name).string() + "': " + error.what());
            }

            if (shaderSource.empty())
                throw std::runtime_error("required shader '" + std::string{shader.name} + "' is empty");

            const auto words = compiler.compile(shaderSource, shader.stage, shader.name);
            if (words.empty())
                throw std::runtime_error(std::format("could not compile shader {}", shader.name));

            vk::ShaderModuleCreateInfo fragmentCreateInfo;
            fragmentCreateInfo.codeSize = words.size() * sizeof(uint32_t);
            fragmentCreateInfo.pCode = words.data();
            auto deviceShaderModule = device_.getDevice().createShaderModule(fragmentCreateInfo);

            compiled.emplace_back(shader, deviceShaderModule);
        }

        shaders_ = std::move(compiled);
        shaderMetas_ = programSpec_.shaders;
    }

    void RenderPipeline::createPipelineLayout() {
        const vk::DescriptorSetLayout setLayout = *descriptorSetLayout_;
        const vk::DescriptorSetLayout materialLayout = *materialDescriptorSetLayout_;
        std::array<vk::DescriptorSetLayout, 2> setLayouts{setLayout, materialLayout};
        // Per-object push constants: the model transform (vertex) and a tint
        // (fragment). Material parameters live in each material's
        // descriptor-backed uniform buffer.
        constexpr vk::PushConstantRange pushConstantRange{
            .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
            .offset = 0,
            .size = sizeof(glm::mat4) + sizeof(glm::vec4),
        };
        const vk::PipelineLayoutCreateInfo createInfo{
            .setLayoutCount = static_cast<uint32_t>(setLayouts.size()),
            .pSetLayouts = setLayouts.data(),
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pushConstantRange,
        };
        pipelineLayout_ = device_.getDevice().createPipelineLayout(createInfo);

        // Shadow program uses frame data in set 0 and material alpha maps in
        // set 1 so masked materials keep their cutout in the depth map.
        const std::array shadowSetLayouts{setLayout, materialLayout};
        constexpr vk::PushConstantRange shadowPushConstantRange{
            .stageFlags = vk::ShaderStageFlagBits::eVertex,
            .offset = 0,
            .size = sizeof(glm::mat4),
        };
        const vk::PipelineLayoutCreateInfo shadowCreateInfo{
            .setLayoutCount = static_cast<uint32_t>(shadowSetLayouts.size()),
            .pSetLayouts = shadowSetLayouts.data(),
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &shadowPushConstantRange,
        };
        shadowPipelineLayout_ = device_.getDevice().createPipelineLayout(shadowCreateInfo);
    }

    void RenderPipeline::createDescriptorSetLayout() {
        std::vector<vk::DescriptorSetLayoutBinding> bindings{};
        for (const auto &uniformBuffer : uniformRegistry_.getUniformBuffers()) {
            if (uniformBuffer->meta().binding == shadowSamplerBindingInfo.binding)
                throw std::logic_error("frame descriptor binding 1 is reserved for the shadow sampler");
            if (std::ranges::any_of(bindings, [&uniformBuffer](const auto &binding) {
                    return binding.binding == uniformBuffer->meta().binding;
                }))
                throw std::logic_error("frame uniform descriptor bindings must be unique");
            bindings.emplace_back(vk::DescriptorSetLayoutBinding {
                .binding = uniformBuffer->meta().binding,
                .descriptorType = vk::DescriptorType::eUniformBuffer,
                .descriptorCount = 1,
                .stageFlags = stageFlagFor(uniformBuffer->meta().stage),
            });
        }

        // binding 1: the shadow depth map sampled by the lit fragment shader.
        bindings.push_back(shadowSamplerBindingInfo);

        const vk::DescriptorSetLayoutCreateInfo layoutInfo{
            .bindingCount = static_cast<uint32_t>(bindings.size()),
            .pBindings = bindings.data()
        };

        descriptorSetLayout_ = vk::raii::DescriptorSetLayout(device_.getDevice(), layoutInfo);

        // Set 1: one combined image sampler per material map and a parameter UBO.
        materialDescriptorSetLayout_ = device_.getDevice().createDescriptorSetLayout(
            vk::DescriptorSetLayoutCreateInfo{
                .bindingCount = static_cast<uint32_t>(materialSamplerBindings.size()),
                .pBindings = materialSamplerBindings.data(),
            });
    }

    void RenderPipeline::createGraphicsPipeline(const bool alphaBlend) {
        auto built = buildGraphicsPipeline(programSpec_, *pipelineLayout_, alphaBlend);
        if (alphaBlend)
            transparentPipeline_ = std::move(built);
        else
            pipeline_ = std::move(built);
        LOG_INFO("created '{}' {} graphics pipeline using dynamic rendering",
                 programSpec_.name, alphaBlend ? "alpha-blended" : "opaque");
    }

    vk::raii::Pipeline RenderPipeline::buildGraphicsPipeline(
        const ShaderProgramSpec &spec,
        const vk::PipelineLayout &layout,
        const bool alphaBlend) {
        std::vector<vk::PipelineShaderStageCreateInfo> shaderStages;
        shaderStages.reserve(spec.shaders.size());
        for (const auto &shader : spec.shaders) {
            const auto compiled = std::ranges::find_if(shaders_,
                [&shader](const CompiledShader &candidate) { return candidate.meta.name == shader.name; });
            if (compiled == shaders_.end())
                throw std::runtime_error("shader '" + std::string{shader.name} + "' was not compiled");
            const vk::ShaderStageFlagBits stage = shader.stage == ShaderStage::Vertex
                ? vk::ShaderStageFlagBits::eVertex
                : shader.stage == ShaderStage::Fragment
                ? vk::ShaderStageFlagBits::eFragment
                : throw std::invalid_argument("graphics programs support vertex and fragment stages only");
            shaderStages.emplace_back(vk::PipelineShaderStageCreateInfo{
                .stage = stage,
                .module = compiled->module,
                .pName = "main",
            });
        }
        if (shaderStages.empty())
            throw std::invalid_argument("graphics program must contain at least one shader stage");

        std::vector<vk::VertexInputAttributeDescription> vertexAttributes;
        constexpr vk::VertexInputBindingDescription vertexBinding{
            .binding = 0,
            .stride = sizeof(types::Vertex),
            .inputRate = vk::VertexInputRate::eVertex,
        };
        const auto vertexInputState = makeVertexInputState(
            spec.vertexAttributes, vertexBinding, vertexAttributes);

        vk::PipelineRenderingCreateInfo renderingInfo;
        renderingInfo.colorAttachmentCount = spec.depthOnly ? 0u : 1u;
        renderingInfo.pColorAttachmentFormats = spec.depthOnly ? nullptr : &colorFormat_;
        renderingInfo.depthAttachmentFormat = depthFormat_;

        constexpr vk::PipelineInputAssemblyStateCreateInfo inputAssemblyState{
            .topology = vk::PrimitiveTopology::eTriangleList,
            .primitiveRestartEnable = false,
        };
        constexpr vk::PipelineViewportStateCreateInfo viewportState{
            .viewportCount = 1,
            .scissorCount = 1,
        };

        vk::PipelineRasterizationStateCreateInfo rasterizationState;
        rasterizationState.depthClampEnable = false;
        rasterizationState.rasterizerDiscardEnable = false;
        rasterizationState.polygonMode = vk::PolygonMode::eFill;
        rasterizationState.cullMode = spec.cullMode;
        rasterizationState.frontFace = vk::FrontFace::eCounterClockwise;
        rasterizationState.depthBiasEnable = spec.depthBias;
        rasterizationState.depthBiasConstantFactor = spec.depthBiasConstantFactor;
        rasterizationState.depthBiasSlopeFactor = spec.depthBiasSlopeFactor;
        rasterizationState.lineWidth = 1.0f;

        constexpr vk::PipelineMultisampleStateCreateInfo multisampleState{
            .rasterizationSamples = vk::SampleCountFlagBits::e1,
        };
        vk::PipelineDepthStencilStateCreateInfo depthStencilState;
        depthStencilState.depthTestEnable = true;
        depthStencilState.depthWriteEnable = spec.depthWrite && !alphaBlend;
        depthStencilState.depthCompareOp = vk::CompareOp::eLessOrEqual;
        depthStencilState.depthBoundsTestEnable = false;
        depthStencilState.minDepthBounds = 0.0f;
        depthStencilState.maxDepthBounds = 1.0f;

        const vk::PipelineColorBlendAttachmentState colorBlendAttachment{
            .blendEnable = alphaBlend,
            .srcColorBlendFactor = vk::BlendFactor::eSrcAlpha,
            .dstColorBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha,
            .colorBlendOp = vk::BlendOp::eAdd,
            .srcAlphaBlendFactor = vk::BlendFactor::eOne,
            .dstAlphaBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha,
            .alphaBlendOp = vk::BlendOp::eAdd,
            .colorWriteMask = vk::ColorComponentFlagBits::eR |
                              vk::ColorComponentFlagBits::eG |
                              vk::ColorComponentFlagBits::eB |
                              vk::ColorComponentFlagBits::eA,
        };
        const vk::PipelineColorBlendStateCreateInfo colorBlendState{
            .attachmentCount = spec.depthOnly ? 0u : 1u,
            .pAttachments = spec.depthOnly ? nullptr : &colorBlendAttachment,
        };
        constexpr vk::DynamicState dynamicStates[]{
            vk::DynamicState::eViewport,
            vk::DynamicState::eScissor,
        };
        const vk::PipelineDynamicStateCreateInfo dynamicState{
            .dynamicStateCount = static_cast<uint32_t>(std::size(dynamicStates)),
            .pDynamicStates = dynamicStates,
        };

        vk::GraphicsPipelineCreateInfo createInfo;
        createInfo.pNext = &renderingInfo;
        createInfo.stageCount = static_cast<uint32_t>(shaderStages.size());
        createInfo.pStages = shaderStages.data();
        createInfo.pVertexInputState = &vertexInputState;
        createInfo.pInputAssemblyState = &inputAssemblyState;
        createInfo.pViewportState = &viewportState;
        createInfo.pRasterizationState = &rasterizationState;
        createInfo.pMultisampleState = &multisampleState;
        createInfo.pDepthStencilState = &depthStencilState;
        createInfo.pColorBlendState = &colorBlendState;
        createInfo.pDynamicState = &dynamicState;
        createInfo.layout = layout;
        createInfo.renderPass = nullptr;
        createInfo.subpass = 0;
        return device_.getDevice().createGraphicsPipeline(nullptr, createInfo);
    }

    void RenderPipeline::createShadowPipeline() {
        const ShaderProgramSpec program = shadowProgram();
        shadowPipeline_ = buildGraphicsPipeline(program, *shadowPipelineLayout_, false);
        LOG_INFO("created '{}' depth-only pipeline using dynamic rendering", program.name);
    }
}
