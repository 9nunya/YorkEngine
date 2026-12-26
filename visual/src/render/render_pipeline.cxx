#include "render/render_pipeline.hxx"

#include <atomic>
#include <thread>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>

#include "render/render_frame.hxx"
#include "render/shader.hxx"
#include "render/stain_atlases.hxx"
#include "render/wound_atlases.hxx"
#include "compute/kernels.hxx"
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
                    {.semantic = VertexAttributeSemantic::Color, .location = 9,
                     .format = vk::Format::eR32G32B32A32Sfloat,
                     .offset = offsetof(types::Vertex, color)},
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
            const std::vector<vk::VertexInputBindingDescription> &bindings,
            const bool instanced,
            const bool grassClumps,
            std::vector<vk::VertexInputAttributeDescription> &outAttributes) {
            outAttributes.clear();
            outAttributes.reserve(attributes.size() + 4);
            for (const auto &attribute : attributes)
                outAttributes.push_back(vk::VertexInputAttributeDescription{
                    .location = attribute.location,
                    .binding = 0,
                    .format = attribute.format,
                    .offset = attribute.offset,
                });
            if (instanced && grassClumps) {
                outAttributes.push_back({.location = 5, .binding = 1, .format = vk::Format::eR32G32B32A32Sfloat,
                                         .offset = offsetof(GrassClump, positionYaw)});
                outAttributes.push_back({.location = 6, .binding = 1, .format = vk::Format::eR32G32B32Sfloat,
                                         .offset = offsetof(GrassClump, spread)});
                outAttributes.push_back({.location = 7, .binding = 1, .format = vk::Format::eR32Uint,
                                         .offset = offsetof(GrassClump, tint)});
            } else if (instanced) {
                for (uint32_t column = 0; column < 4; ++column)
                    outAttributes.push_back(vk::VertexInputAttributeDescription{
                        .location = 5 + column,
                        .binding = 1,
                        .format = vk::Format::eR32G32B32A32Sfloat,
                        .offset = column * static_cast<uint32_t>(sizeof(glm::vec4)),
                    });
                outAttributes.push_back({.location = 10, .binding = 1, .format = vk::Format::eR32G32B32A32Sfloat,
                                         .offset = offsetof(MeshInstanceData, wind)});
            }
            return vk::PipelineVertexInputStateCreateInfo{
                .vertexBindingDescriptionCount = static_cast<uint32_t>(bindings.size()),
                .pVertexBindingDescriptions = bindings.data(),
                .vertexAttributeDescriptionCount = static_cast<uint32_t>(outAttributes.size()),
                .pVertexAttributeDescriptions = outAttributes.data(),
            };
        }
    }

    RenderPipeline::RenderPipeline(Device &device,
        types::UniformRegistry &uniformRegistry)
        : device_{device}, uniformRegistry_{uniformRegistry}, programSpec_{defaultProgram()} {}

    RenderPipeline::~RenderPipeline() {
        {
            const std::lock_guard lock{variantMutex_};
            variantStop_ = true;
        }
        variantReady_.notify_all();
        if (variantThread_.joinable())
            variantThread_.join();
    }

    vk::Pipeline RenderPipeline::getMaterialPipeline(const SolidVariant &variant) const {
        // YORK_MATERIAL_VARIANTS=0 draws everything with the general one.
        static const bool enabled = [] {
            const char *value = std::getenv("YORK_MATERIAL_VARIANTS");
            return value == nullptr || value[0] != '0';
        }();
        const vk::Pipeline general = variant.blended ? *transparentPipeline_
            : variant.cut ? *getPipeline() : *solidPipeline_;
        if (!enabled || variant.kind > 4)
            return general;
        const uint32_t key = variant.kind | (variant.maps & 31u) << 3 | uint32_t{variant.relief} << 8 |
                             uint32_t{variant.marked} << 9 | uint32_t{variant.lite} << 10 |
                             uint32_t{variant.cut} << 11 | uint32_t{variant.blended} << 12 |
                             uint32_t{variant.colourOnly} << 13;
        if (const VkPipeline built = variants_[key].load(std::memory_order_acquire))
            return built;
        if (!variantWanted_[key].exchange(true)) {
            {
                const std::lock_guard lock{variantMutex_};
                variantQueue_.push_back(key);
            }
            variantReady_.notify_one();
        }
        return general;
    }

    void RenderPipeline::buildVariants() {
        for (;;) {
            uint32_t key;
            {
                std::unique_lock lock{variantMutex_};
                variantReady_.wait(lock, [this] { return variantStop_ || !variantQueue_.empty(); });
                if (variantStop_)
                    return;
                key = variantQueue_.front();
                variantQueue_.pop_front();
            }
            const SolidVariant variant{.kind = key & 7u, .maps = key >> 3 & 31u, .relief = (key >> 8 & 1u) != 0,
                                       .marked = (key >> 9 & 1u) != 0, .lite = (key >> 10 & 1u) != 0,
                                       .cut = (key >> 11 & 1u) != 0, .blended = (key >> 12 & 1u) != 0,
                                       .colourOnly = (key >> 13 & 1u) != 0};
            try {
                builtVariants_.push_back(buildGraphicsPipeline(programSpec_, *pipelineLayout_, variant.blended, &variant));
                variants_[key].store(static_cast<VkPipeline>(*builtVariants_.back()), std::memory_order_release);
            } catch (const std::exception &error) {
                LOG_WARN("material pipeline {} not built, the general one stays: {}", key, error.what());
            }
        }
    }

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

    void RenderPipeline::prepareFormats() {
        if (formatsPrepared_)
            return;
        selectColorFormat();
        selectDepthFormat();
        formatsPrepared_ = true;
    }

    void RenderPipeline::initialize() {
        prepareFormats();
        createShaderModules();
        // createRenderPass(); fuck render passes bro
        createDescriptorSetLayout();
        createPipelineLayout();
        createShadowPipeline();
        createVelocityPipeline();
        createGraphicsPipeline(false);
        createGraphicsPipeline(true);
        constexpr SolidVariant general{.kind = 99};
        solidPipeline_ = buildGraphicsPipeline(programSpec_, *pipelineLayout_, false, &general);
        // Only with the engine's own surfaces: another fragment shader may write depth.
        if (programSpec_.shaders.front().name == "standard.vert" && programSpec_.shaders.size() == 2 &&
            programSpec_.shaders.back().name == "standard.frag") {
            ShaderProgramSpec depthFirst = programSpec_;
            depthFirst.name = "depth first";
            depthFirst.shaders.erase(depthFirst.shaders.begin() + 1, depthFirst.shaders.end());
            depthFirst.depthFirst = true;
            depthFirstPipeline_ = buildGraphicsPipeline(depthFirst, *pipelineLayout_, false);
        }
        variantThread_ = std::thread{[this] { buildVariants(); }};
    }

    std::span<const ShaderMeta> RenderPipeline::engineShaders() {
        // Graphics programs, then the compute kernels (compute/kernels.hxx):
        // one list, so the game builder packs and the compile test checks
        // every one of them.
        static const std::vector<ShaderMeta> shaders = [] {
            std::vector<ShaderMeta> all{
            {ShaderStage::Vertex, "standard.vert"},
            {ShaderStage::Fragment, "standard.frag"},
            {ShaderStage::Fragment, "grass.frag"},
            {ShaderStage::Fragment, "grass_opaque.frag"},
            {ShaderStage::Vertex, "grass.vert"},
            {ShaderStage::Vertex, "grass_shadow.vert"},
            {ShaderStage::Vertex, "shadow.vert"},
            {ShaderStage::Fragment, "shadow.frag"},
            {ShaderStage::Vertex, "vignette.vert"},
            {ShaderStage::Fragment, "vignette.frag"},
            {ShaderStage::Vertex, "ui.vert"},
            {ShaderStage::Fragment, "ui.frag"},
            {ShaderStage::Vertex, "fullscreen.vert"},
            {ShaderStage::Fragment, "bloom_down.frag"},
            {ShaderStage::Fragment, "bloom_up.frag"},
            {ShaderStage::Fragment, "luminance.frag"},
            {ShaderStage::Fragment, "tonemap.frag"},
            {ShaderStage::Fragment, "sky_map.frag"},
            {ShaderStage::Fragment, "clouds.frag"},
            {ShaderStage::Fragment, "sky.frag"},
            {ShaderStage::Fragment, "volumetric.frag"},
            {ShaderStage::Fragment, "volumetric_apply.frag"},
            {ShaderStage::Vertex, "standard_instanced.vert"},
            {ShaderStage::Vertex, "foliage_instanced.vert"},
            {ShaderStage::Vertex, "shadow_instanced.vert"},
            {ShaderStage::Fragment, "sun_rays_mask.frag"},
            {ShaderStage::Fragment, "sun_rays_blur.frag"},
            {ShaderStage::Fragment, "sun_rays_apply.frag"},
            {ShaderStage::Fragment, "dof_coc.frag"},
            {ShaderStage::Fragment, "dof_blur.frag"},
            {ShaderStage::Fragment, "dof_apply.frag"},
            {ShaderStage::Fragment, "motion_blur.frag"},
            {ShaderStage::Fragment, "motion_tiles.frag"},
            {ShaderStage::Vertex, "velocity.vert"},
            {ShaderStage::Fragment, "velocity.frag"},
            {ShaderStage::Fragment, "gtao.frag"},
            {ShaderStage::Fragment, "ao_apply.frag"},
            {ShaderStage::Fragment, "aa.frag"},
            {ShaderStage::Fragment, "aa_present.frag"},
            {ShaderStage::Fragment, "ssr.frag"},
            {ShaderStage::Fragment, "ssr_apply.frag"},
            {ShaderStage::Fragment, "gpu_rating.frag"},
            {ShaderStage::Vertex, "fluid_particle.vert"},
            {ShaderStage::Fragment, "fluid_opaque.frag"},
            {ShaderStage::Fragment, "fluid_surface_depth.frag"},
            {ShaderStage::Fragment, "fluid_thickness.frag"},
            {ShaderStage::Fragment, "fluid_filter.frag"},
            {ShaderStage::Fragment, "fluid_composite.frag"},
            {ShaderStage::Fragment, "fluid_sprite.frag"},
            {ShaderStage::Vertex, "particle.vert"},
            {ShaderStage::Fragment, "particle.frag"},
            {ShaderStage::Vertex, "particle_ribbon.vert"},
            {ShaderStage::Fragment, "particle_ribbon.frag"},
            {ShaderStage::Vertex, "fluid_sheet.vert"},
            {ShaderStage::Fragment, "fluid_sheet.frag"},
            {ShaderStage::Vertex, "fluid_thread.vert"},
            {ShaderStage::Fragment, "fluid_thread.frag"},
            {ShaderStage::Vertex, "fluid_trail.vert"},
            {ShaderStage::Fragment, "fluid_trail.frag"},
            {ShaderStage::Vertex, "fluid_spray.vert"},
            {ShaderStage::Fragment, "fluid_spray.frag"},
            {ShaderStage::Vertex, "fluid_shadow.vert"},
            {ShaderStage::Fragment, "fluid_shadow.frag"},
            {ShaderStage::Vertex, "fluid_stain.vert"},
            {ShaderStage::Fragment, "fluid_stain.frag"},
            {ShaderStage::Fragment, "fluid_stain_composite.frag"},
            {ShaderStage::Fragment, "fluid_pool.frag"},
            {ShaderStage::Vertex, "stain/uv.vert"},
            {ShaderStage::Fragment, "stain/mask.frag"},
            {ShaderStage::Fragment, "stain/splat.frag"},
            {ShaderStage::Vertex, "stain/wound.vert"},
            {ShaderStage::Fragment, "stain/wound.frag"},
            };
            for (const ShaderMeta &kernel : compute::kernelShaders())
                all.push_back(kernel);
            return all;
        }();
        return shaders;
    }

    bool RenderPipeline::didCompileShader(std::string_view name) {
        return std::ranges::any_of(shaders_.begin(), shaders_.end(), [&name](const auto &shader) {
            return shader.meta.name == name;
        });
    }

    void RenderPipeline::selectColorFormat() {
        if (device_.isHeadless()) {
            constexpr auto required = vk::FormatFeatureFlagBits::eColorAttachment |
                                      vk::FormatFeatureFlagBits::eColorAttachmentBlend |
                                      vk::FormatFeatureFlagBits::eSampledImage |
                                      vk::FormatFeatureFlagBits::eSampledImageFilterLinear |
                                      vk::FormatFeatureFlagBits::eTransferSrc;
            for (const auto format : {vk::Format::eB8G8R8A8Srgb, vk::Format::eR8G8B8A8Srgb}) {
                const auto features = device_.getPhysicalDevice().getFormatProperties(format).optimalTilingFeatures;
                if ((features & required) == required) {
                    colorFormat_ = format;
                    LOG_INFO("selected windowless render colour format: {}", vk::to_string(colorFormat_));
                    return;
                }
            }
            throw std::runtime_error("No 8-bit sRGB attachment supports windowless render and readback");
        }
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
        // Screen-effect, post-process and UI programs are built elsewhere but
        // loaded here, the same way as every other engine shader.
        // YorkCompute kernels (compute/) are built by compute::Context; the
        // stain atlas update (stain/) is the renderer's own and built here.
        for (const ShaderMeta &effect : engineShaders())
            if ((effect.stage != ShaderStage::Compute || effect.name.starts_with("stain/")) &&
                std::ranges::none_of(metas, [&](const ShaderMeta &meta) { return meta.name == effect.name; }))
                metas.push_back(effect);
        // Games packed before the UI overlay existed carry no UI shaders.
        const auto optional = [](const std::string_view name) { return name == "ui.vert" || name == "ui.frag"; };

        std::vector<CompiledShader> compiled{};

        const auto root = !shaderDirectory_.empty() ? shaderDirectory_ :
#if defined(YORK_SOURCE_ROOT)
            std::filesystem::path{YORK_SOURCE_ROOT} / "shaders";
#else
            std::filesystem::current_path() / "shaders";
#endif
        // Packed games get ready-made SPIR-V. From source, shaderc is the slow
        // part of startup and each shader is independent, so compile them across
        // threads (one compiler per thread) and make the Vulkan modules after,
        // in the original order.
        struct Job {
            const ShaderMeta *meta{};
            std::vector<uint32_t> words;
            std::string error;
        };
        std::vector<Job> jobs;
        for (const auto &shader : metas)
            if (!didCompileShader(shader.name))
                jobs.push_back({&shader, {}, {}});

        if (!shaderProvider_ && !jobs.empty()) {
            std::atomic<std::size_t> next{0};
            const auto work = [&] {
                const ShaderCompiler compiler;
                for (std::size_t i = next.fetch_add(1); i < jobs.size(); i = next.fetch_add(1)) {
                    Job &job = jobs[i];
                    try {
                        std::string source;
                        try {
                            source = expandIncludes(util::fs::read_file_string(root / job.meta->name), root);
                        } catch (const std::runtime_error &error) {
                            throw std::runtime_error(
                                "could not load required shader '" + std::string{job.meta->name} +
                                "' from '" + (root / job.meta->name).string() + "': " + error.what());
                        }
                        if (source.empty())
                            throw std::runtime_error("required shader '" + std::string{job.meta->name} + "' is empty");
                        job.words = compiler.compile(source, job.meta->stage, job.meta->name);
                        if (job.words.empty())
                            throw std::runtime_error(std::format("could not compile shader {}", job.meta->name));
                    } catch (const std::exception &error) {
                        job.error = error.what();
                    }
                }
            };
            const unsigned threads = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
            std::vector<std::thread> pool;
            for (unsigned i = 1; i < threads; ++i)
                pool.emplace_back(work);
            work();
            for (std::thread &thread : pool)
                thread.join();
        }

        for (Job &job : jobs) {
            const ShaderMeta &shader = *job.meta;
            // Packed game: SPIR-V comes straight from the game data, so there
            // is no GLSL to read and no shaderc at runtime.
            if (shaderProvider_) {
                const auto words = shaderProvider_(shader.name);
                if (!words && optional(shader.name))
                    continue;
                if (!words)
                    throw std::runtime_error("shader missing from game data: " + std::string{shader.name});
                vk::ShaderModuleCreateInfo createInfo;
                createInfo.codeSize = words->size() * sizeof(uint32_t);
                createInfo.pCode = words->data();
                auto providedModule = device_.getDevice().createShaderModule(createInfo);
                compiled.emplace_back(shader, providedModule);
                continue;
            }
            if (!job.error.empty())
                throw std::runtime_error(job.error);

            vk::ShaderModuleCreateInfo fragmentCreateInfo;
            fragmentCreateInfo.codeSize = job.words.size() * sizeof(uint32_t);
            fragmentCreateInfo.pCode = job.words.data();
            auto deviceShaderModule = device_.getDevice().createShaderModule(fragmentCreateInfo);

            compiled.emplace_back(shader, deviceShaderModule);
        }

        shaders_ = std::move(compiled);
        shaderMetas_ = programSpec_.shaders;
    }

    bool RenderPipeline::hasShader(const std::string_view name) const {
        return std::ranges::any_of(shaders_, [name](const CompiledShader &candidate) { return candidate.meta.name == name; });
    }

    vk::ShaderModule RenderPipeline::shaderModule(const std::string_view name) const {
        const auto compiled = std::ranges::find_if(shaders_,
            [name](const CompiledShader &candidate) { return candidate.meta.name == name; });
        if (compiled == shaders_.end())
            throw std::runtime_error("shader '" + std::string{name} + "' was not compiled");
        return *compiled->module;
    }

    void RenderPipeline::createPipelineLayout() {
        const vk::DescriptorSetLayout setLayout = *descriptorSetLayout_;
        const vk::DescriptorSetLayout materialLayout = *materialDescriptorSetLayout_;
        // Set 2: the part's stain atlas (StainAtlases), read by standard.frag.
        // Set 3: its wounds (WoundAtlases).
        std::array<vk::DescriptorSetLayout, 4> setLayouts{setLayout, materialLayout, *stainDescriptorSetLayout_,
                                                          *woundDescriptorSetLayout_};
        // Per-object push constants: the model transform (vertex) and a tint
        // (fragment). Material parameters live in each material's
        // descriptor-backed uniform buffer.
        constexpr vk::PushConstantRange pushConstantRange{
            .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
            .offset = 0,
            // model, tint, batch parameters (wind sway).
            .size = sizeof(glm::mat4) + 2 * sizeof(glm::vec4),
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
            // model, batch parameters (wind sway), grass distance LOD.
            .size = sizeof(glm::mat4) + 2 * sizeof(glm::vec4),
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
            if (uniformBuffer->meta().binding == shadowSamplerBindingInfo.binding || uniformBuffer->meta().binding == 2 ||
                uniformBuffer->meta().binding == 3 || uniformBuffer->meta().binding == 4 ||
                uniformBuffer->meta().binding == 5)
                throw std::logic_error("frame descriptor bindings 1-5 are reserved for the shadow, sky, puddle and lamp shadow maps and the light probes");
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
        // binding 2: the sky map (Atmosphere): sky radiance and its blurred
        // mips, for image lighting and the sky, cloud and fog passes.
        bindings.push_back(vk::DescriptorSetLayoutBinding{
            .binding = 2,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eFragment,
        });
        // binding 3: the liquid stain map (the GPU liquid's pools and residue
        // on the ground), read by the grass's vertex shader.
        bindings.push_back(vk::DescriptorSetLayoutBinding{
            .binding = 3,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
        });

        // binding 5: the light probes (light_probes.glsl).
        bindings.push_back(vk::DescriptorSetLayoutBinding{
            .binding = 5,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eFragment,
        });
        // binding 4: the point and spot lights' shadow atlas (lamp_shadow.glsl).
        bindings.push_back(vk::DescriptorSetLayoutBinding{
            .binding = 4,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eFragment,
        });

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

        // Set 2: StainAtlases' contract, defined identically there, so its
        // sets bind with this layout.
        const auto stainBindings = StainAtlases::sampleBindings();
        stainDescriptorSetLayout_ = device_.getDevice().createDescriptorSetLayout(
            vk::DescriptorSetLayoutCreateInfo{
                .bindingCount = static_cast<uint32_t>(stainBindings.size()),
                .pBindings = stainBindings.data(),
            });
        const auto woundBindings = WoundAtlases::sampleBindings();
        woundDescriptorSetLayout_ = device_.getDevice().createDescriptorSetLayout(
            vk::DescriptorSetLayoutCreateInfo{
                .bindingCount = static_cast<uint32_t>(woundBindings.size()),
                .pBindings = woundBindings.data(),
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
        const bool alphaBlend, const SolidVariant *solid) const {
        // standard.frag's constants; programs without them ignore them.
        const std::array<uint32_t, 7> constants = solid == nullptr
            ? std::array<uint32_t, 7>{}
            : std::array<uint32_t, 7>{!solid->cut && !solid->blended, solid->kind, solid->marked, solid->maps, solid->relief && !solid->lite,
                                      solid->lite, solid->colourOnly};
        std::array<vk::SpecializationMapEntry, 7> entries;
        for (uint32_t id = 0; id < entries.size(); ++id)
            entries[id] = vk::SpecializationMapEntry{.constantID = id, .offset = id * static_cast<uint32_t>(sizeof(uint32_t)),
                           .size = sizeof(uint32_t)};
        const vk::SpecializationInfo solidInfo{
            .mapEntryCount = static_cast<uint32_t>(entries.size()), .pMapEntries = entries.data(),
            .dataSize = sizeof(constants), .pData = constants.data()};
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
                .pSpecializationInfo = solid != nullptr && stage == vk::ShaderStageFlagBits::eFragment ? &solidInfo : nullptr,
            });
        }
        if (shaderStages.empty())
            throw std::invalid_argument("graphics program must contain at least one shader stage");

        std::vector<vk::VertexInputAttributeDescription> vertexAttributes;
        std::vector<vk::VertexInputBindingDescription> vertexBindings{{
            .binding = 0,
            .stride = sizeof(types::Vertex),
            .inputRate = vk::VertexInputRate::eVertex,
        }};
        if (spec.instanced)
            vertexBindings.push_back({
                .binding = 1,
                .stride = static_cast<uint32_t>(spec.grassClumps ? sizeof(GrassClump) : sizeof(MeshInstanceData)),
                .inputRate = vk::VertexInputRate::eInstance,
            });
        const auto vertexInputState = makeVertexInputState(
            spec.vertexAttributes, vertexBindings, spec.instanced, spec.grassClumps, vertexAttributes);

        vk::PipelineRenderingCreateInfo renderingInfo;
        // Scene programs write linear HDR; PostProcess exposes and tonemaps
        // it. Opaque ones also write their ambient light to a second target
        // (the opaque scene pass has both) for ambient occlusion.
        // Depth-only ones have one that is not there: depthOnlyRendering().
        const uint32_t colorCount = spec.depthOnly || alphaBlend ? 1u : kOpaqueTargets;
        static constexpr vk::Format noFormat = vk::Format::eUndefined;
        static constexpr std::array<vk::Format, kOpaqueTargets> sceneFormats{kSceneColorFormat, kAmbientFormat,
                                                                             kSurfaceFormat};
        renderingInfo.colorAttachmentCount = colorCount;
        renderingInfo.pColorAttachmentFormats = spec.depthOnly ? &noFormat : sceneFormats.data();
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
        const vk::PipelineColorBlendAttachmentState plainAttachment{
            .blendEnable = false,
            .colorWriteMask = solid != nullptr && solid->colourOnly ? vk::ColorComponentFlags{} : vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                              vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
        };
        std::array<vk::PipelineColorBlendAttachmentState, kOpaqueTargets> colorBlendAttachments{
            colorBlendAttachment, plainAttachment, plainAttachment,
        };
        if (spec.depthFirst)
            colorBlendAttachments.fill({.blendEnable = false, .colorWriteMask = {}});
        const vk::PipelineColorBlendStateCreateInfo colorBlendState{
            .attachmentCount = colorCount,
            .pAttachments = colorCount == 0 ? nullptr : colorBlendAttachments.data(),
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

    void RenderPipeline::createVelocityPipeline() {
        const vk::DescriptorSetLayout setLayout = *descriptorSetLayout_;
        constexpr vk::PushConstantRange push{
            .stageFlags = vk::ShaderStageFlagBits::eVertex, .offset = 0, .size = 2 * sizeof(glm::mat4)};
        velocityPipelineLayout_ = device_.getDevice().createPipelineLayout(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1, .pSetLayouts = &setLayout, .pushConstantRangeCount = 1, .pPushConstantRanges = &push});

        const std::array stages{
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eVertex, .module = shaderModule("velocity.vert"), .pName = "main"},
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eFragment, .module = shaderModule("velocity.frag"), .pName = "main"},
        };
        const std::array vertexBindings{
            vk::VertexInputBindingDescription{0, sizeof(types::Vertex), vk::VertexInputRate::eVertex},
            vk::VertexInputBindingDescription{1, sizeof(types::Vertex), vk::VertexInputRate::eVertex},
        };
        const std::array attributes{
            vk::VertexInputAttributeDescription{0, 0, vk::Format::eR32G32B32Sfloat, offsetof(types::Vertex, position)},
            vk::VertexInputAttributeDescription{1, 1, vk::Format::eR32G32B32Sfloat, offsetof(types::Vertex, position)},
        };
        const vk::PipelineVertexInputStateCreateInfo vertexInput{
            .vertexBindingDescriptionCount = static_cast<uint32_t>(vertexBindings.size()),
            .pVertexBindingDescriptions = vertexBindings.data(),
            .vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size()),
            .pVertexAttributeDescriptions = attributes.data()};
        constexpr vk::PipelineInputAssemblyStateCreateInfo assembly{.topology = vk::PrimitiveTopology::eTriangleList};
        constexpr vk::PipelineViewportStateCreateInfo viewport{.viewportCount = 1, .scissorCount = 1};
        // The same surface drawn again: its transform is multiplied out in
        // another order than the scene's, so pull it a hair toward the eye.
        const vk::PipelineRasterizationStateCreateInfo raster{
            .polygonMode = vk::PolygonMode::eFill, .cullMode = vk::CullModeFlagBits::eNone,
            .frontFace = vk::FrontFace::eCounterClockwise, .depthBiasEnable = true,
            .depthBiasConstantFactor = -32.0f, .depthBiasSlopeFactor = -1.0f, .lineWidth = 1.0f};
        constexpr vk::PipelineMultisampleStateCreateInfo multisample{
            .rasterizationSamples = vk::SampleCountFlagBits::e1};
        const vk::PipelineDepthStencilStateCreateInfo depth{
            .depthTestEnable = true, .depthWriteEnable = false, .depthCompareOp = vk::CompareOp::eLessOrEqual,
            .minDepthBounds = 0.0f, .maxDepthBounds = 1.0f};
        const vk::PipelineColorBlendAttachmentState attachment{
            .blendEnable = false,
            .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG};
        const vk::PipelineColorBlendStateCreateInfo blend{.attachmentCount = 1, .pAttachments = &attachment};
        constexpr std::array dynamics{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
        const vk::PipelineDynamicStateCreateInfo dynamic{
            .dynamicStateCount = static_cast<uint32_t>(dynamics.size()), .pDynamicStates = dynamics.data()};
        constexpr vk::Format format = kVelocityFormat;
        const vk::PipelineRenderingCreateInfo rendering{
            .colorAttachmentCount = 1, .pColorAttachmentFormats = &format, .depthAttachmentFormat = depthFormat_};
        velocityPipeline_ = device_.getDevice().createGraphicsPipeline(nullptr, vk::GraphicsPipelineCreateInfo{
            .pNext = &rendering,
            .stageCount = static_cast<uint32_t>(stages.size()), .pStages = stages.data(),
            .pVertexInputState = &vertexInput, .pInputAssemblyState = &assembly, .pViewportState = &viewport,
            .pRasterizationState = &raster, .pMultisampleState = &multisample, .pDepthStencilState = &depth,
            .pColorBlendState = &blend, .pDynamicState = &dynamic, .layout = *velocityPipelineLayout_});
    }

    vk::RenderingInfo RenderPipeline::depthOnlyRendering(const vk::Rect2D area, const vk::RenderingAttachmentInfo &depth) {
        static const vk::RenderingAttachmentInfo none{};
        return vk::RenderingInfo{.renderArea = area, .layerCount = 1, .colorAttachmentCount = 1,
                                 .pColorAttachments = &none, .pDepthAttachment = &depth};
    }

    void RenderPipeline::createShadowPipeline() {
        const ShaderProgramSpec program = shadowProgram();
        shadowPipeline_ = buildGraphicsPipeline(program, *shadowPipelineLayout_, false);
        LOG_INFO("created '{}' depth-only pipeline using dynamic rendering", program.name);
        ShaderProgramSpec solidShadow = program;
        solidShadow.name = "shadow (solid)";
        solidShadow.shaders.erase(solidShadow.shaders.begin() + 1, solidShadow.shaders.end());
        solidShadowPipeline_ = buildGraphicsPipeline(solidShadow, *shadowPipelineLayout_, false);
        // Instanced variants (vegetation): same programs, model per instance.
        ShaderProgramSpec instancedShadow = program;
        instancedShadow.name = "shadow (instanced)";
        instancedShadow.shaders.front() = ShaderMeta{ShaderStage::Vertex, "shadow_instanced.vert"};
        instancedShadow.instanced = true;
        instancedShadowPipeline_ = buildGraphicsPipeline(instancedShadow, *shadowPipelineLayout_, false);
        ShaderProgramSpec instanced = defaultProgram();
        instanced.name = "standard (instanced)";
        instanced.shaders.front() = ShaderMeta{ShaderStage::Vertex, "standard_instanced.vert"};
        instanced.instanced = true;
        instancedPipeline_ = buildGraphicsPipeline(instanced, *pipelineLayout_, false);
        // Far trees only need a normal, UV and colour for the lean lighting.
        ShaderProgramSpec foliage = instanced;
        foliage.name = "foliage (instanced)";
        foliage.shaders = {
            {ShaderStage::Vertex, "foliage_instanced.vert"},
            {ShaderStage::Fragment, "grass.frag"},
        };
        std::erase_if(foliage.vertexAttributes, [](const ShaderVertexAttribute &attribute) {
            return attribute.location == 3 || attribute.location == 4;
        });
        foliagePipeline_ = buildGraphicsPipeline(foliage, *pipelineLayout_, false);
        // Grass and ground foliage: compact resident clumps (GrassClump on
        // binding 1) rebuilt, thinned and trampled in grass.vert, shaded by the
        // lean grass.frag. The mesh only needs position, uv, normal and uv1.
        const std::vector<ShaderVertexAttribute> grassVertex{
            {.semantic = VertexAttributeSemantic::Position, .location = 0,
             .format = vk::Format::eR32G32B32Sfloat, .offset = offsetof(types::Vertex, position)},
            {.semantic = VertexAttributeSemantic::Uv, .location = 1,
             .format = vk::Format::eR32G32Sfloat, .offset = offsetof(types::Vertex, uv)},
            {.semantic = VertexAttributeSemantic::Normal, .location = 2,
             .format = vk::Format::eR32G32B32Sfloat, .offset = offsetof(types::Vertex, normal)},
            // Per blade: its own random and root-to-tip (grass_instance.glsl).
            {.semantic = VertexAttributeSemantic::Uv1, .location = 4,
             .format = vk::Format::eR32G32Sfloat, .offset = offsetof(types::Vertex, uv1)},
        };
        ShaderProgramSpec grass = instanced;
        grass.name = "grass (instanced)";
        grass.shaders = {
            {ShaderStage::Vertex, "grass.vert"},
            {ShaderStage::Fragment, "grass.frag"},
        };
        grass.vertexAttributes = grassVertex;
        grass.grassClumps = true;
        grassPipeline_ = buildGraphicsPipeline(grass, *pipelineLayout_, false);
        // No discard in either pass for solid blades. Tile GPUs can reject
        // hidden fragments before running lighting, even under dense overlap.
        grass.name = "solid grass";
        grass.shaders.back() = ShaderMeta{ShaderStage::Fragment, "grass_opaque.frag"};
        opaqueGrassPipeline_ = buildGraphicsPipeline(grass, *pipelineLayout_, false);
        // Its shadow: the same clumps into a cascade, cut out by shadow.frag.
        ShaderProgramSpec grassShadow = program;
        grassShadow.name = "grass shadow (instanced)";
        grassShadow.shaders = {
            {ShaderStage::Vertex, "grass_shadow.vert"},
            {ShaderStage::Fragment, "shadow.frag"},
        };
        grassShadow.vertexAttributes = grassVertex;
        grassShadow.instanced = true;
        grassShadow.grassClumps = true;
        grassShadowPipeline_ = buildGraphicsPipeline(grassShadow, *shadowPipelineLayout_, false);
        grassShadow.shaders.pop_back(); // Depth only, no alpha test.
        opaqueGrassShadowPipeline_ = buildGraphicsPipeline(grassShadow, *shadowPipelineLayout_, false);
    }
}
