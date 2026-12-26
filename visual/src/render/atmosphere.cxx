#include "render/atmosphere.hxx"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <functional>
#include <thread>
#include <vector>

#include <glm/glm.hpp>

#include "util/logger.hxx"
#include "util/vulkan.hxx"

namespace york::render {
    namespace {
        constexpr vk::Format kLayerFormat = RenderPipeline::kSceneColorFormat;
        constexpr vk::Format kNoiseFormat = vk::Format::eR8G8B8A8Unorm;
        constexpr uint32_t kShapeSize = 64;
        constexpr uint32_t kDetailSize = 32;

        // ---- Tileable procedural noise for the clouds (built once) --------

        [[nodiscard]] uint32_t hash(uint32_t x) {
            x ^= x >> 16;
            x *= 0x7feb352dU;
            x ^= x >> 15;
            x *= 0x846ca68bU;
            x ^= x >> 16;
            return x;
        }

        [[nodiscard]] uint32_t hashCell(const glm::ivec3 c, const uint32_t seed) {
            return hash(static_cast<uint32_t>(c.x) * 73856093U ^ static_cast<uint32_t>(c.y) * 19349663U ^
                        static_cast<uint32_t>(c.z) * 83492791U ^ seed);
        }

        [[nodiscard]] glm::vec3 randomPoint(const glm::ivec3 c, const uint32_t seed) {
            const uint32_t h = hashCell(c, seed);
            return {static_cast<float>(h & 1023U) / 1023.0f, static_cast<float>((h >> 10) & 1023U) / 1023.0f,
                    static_cast<float>((h >> 20) & 1023U) / 1023.0f};
        }

        [[nodiscard]] glm::ivec3 wrap(const glm::ivec3 c, const int period) {
            return ((c % period) + period) % period;
        }

        // One feature point per cell, wrapping every `cells` cells so the volume
        // tiles. Kept in a table: a volume asks for each of them thousands of times.
        class Worley {
        public:
            Worley(const int cells, const uint32_t seed) : cells_{cells} {
                points_.reserve(static_cast<std::size_t>(cells) * cells * cells);
                for (int z = 0; z < cells; ++z)
                    for (int y = 0; y < cells; ++y)
                        for (int x = 0; x < cells; ++x)
                            points_.push_back(randomPoint({x, y, z}, seed));
            }

            // Distance from p01 (each axis 0..1) to the nearest one.
            [[nodiscard]] float operator()(const glm::vec3 p01) const {
                const glm::vec3 p = p01 * static_cast<float>(cells_);
                const glm::ivec3 base{glm::floor(p)};
                float nearest = 100.0f;
                for (int z = base.z - 1; z <= base.z + 1; ++z)
                    for (int y = base.y - 1; y <= base.y + 1; ++y)
                        for (int x = base.x - 1; x <= base.x + 1; ++x) {
                            const glm::vec3 away = glm::vec3{glm::ivec3{x, y, z}} +
                                points_[(static_cast<std::size_t>(inside(z)) * cells_ + inside(y)) * cells_ + inside(x)] - p;
                            nearest = std::min(nearest, glm::dot(away, away));
                        }
                return std::clamp(std::sqrt(nearest), 0.0f, 1.0f);
            }

        private:
            [[nodiscard]] int inside(const int c) const { return c < 0 ? c + cells_ : c >= cells_ ? c - cells_ : c; }

            int cells_;
            std::vector<glm::vec3> points_;
        };

        class WorleyFbm {
        public:
            WorleyFbm(const int cells, const uint32_t seed)
                : coarse_{cells, seed}, middle_{cells * 2, seed + 1}, fine_{cells * 4, seed + 2} {}

            [[nodiscard]] float operator()(const glm::vec3 p) const {
                return 1.0f - (coarse_(p) * 0.625f + middle_(p) * 0.25f + fine_(p) * 0.125f);
            }

        private:
            Worley coarse_, middle_, fine_;
        };

        [[nodiscard]] float gradientDot(const glm::ivec3 c, const glm::vec3 offset, const int period) {
            static constexpr glm::vec3 gradients[12]{
                {1, 1, 0}, {-1, 1, 0}, {1, -1, 0}, {-1, -1, 0}, {1, 0, 1}, {-1, 0, 1},
                {1, 0, -1}, {-1, 0, -1}, {0, 1, 1}, {0, -1, 1}, {0, 1, -1}, {0, -1, -1},
            };
            return glm::dot(gradients[hashCell(wrap(c, period), 977U) % 12U], offset);
        }

        [[nodiscard]] float perlin(const glm::vec3 p01, const int period) {
            const glm::vec3 p = p01 * static_cast<float>(period);
            const glm::ivec3 i{glm::floor(p)};
            const glm::vec3 f = p - glm::vec3{i};
            const glm::vec3 u = f * f * f * (f * (f * 6.0f - 15.0f) + 10.0f);
            const auto corner = [&](const int x, const int y, const int z) {
                return gradientDot(i + glm::ivec3{x, y, z}, f - glm::vec3{x, y, z}, period);
            };
            const float x00 = glm::mix(corner(0, 0, 0), corner(1, 0, 0), u.x);
            const float x10 = glm::mix(corner(0, 1, 0), corner(1, 1, 0), u.x);
            const float x01 = glm::mix(corner(0, 0, 1), corner(1, 0, 1), u.x);
            const float x11 = glm::mix(corner(0, 1, 1), corner(1, 1, 1), u.x);
            return glm::mix(glm::mix(x00, x10, u.y), glm::mix(x01, x11, u.y), u.z);
        }

        [[nodiscard]] uint8_t unorm(const float value) {
            return static_cast<uint8_t>(std::clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f);
        }

        // Calls slice(z) for every z below `size`, on a few threads.
        void forEachSlice(const uint32_t size, const std::function<void(uint32_t)> &slice) {
            std::atomic<uint32_t> next{0};
            const auto work = [&] {
                for (uint32_t z = next++; z < size; z = next++)
                    slice(z);
            };
            std::vector<std::thread> threads;
            const unsigned helpers = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 4u) - 1;
            threads.reserve(helpers);
            try {
                for (unsigned i = 0; i < helpers; ++i)
                    threads.emplace_back(work);
            } catch (...) {
                // Those there are do the rest.
            }
            work();
            for (std::thread &thread : threads)
                thread.join();
        }

        // R: Perlin-Worley (billowy base shape), GBA: Worley FBM at three scales.
        [[nodiscard]] std::vector<uint8_t> shapeVolume() {
            std::vector<uint8_t> texels(kShapeSize * kShapeSize * kShapeSize * 4);
            const WorleyFbm at4{4, 11U}, at8{8, 23U}, at16{16, 37U};
            forEachSlice(kShapeSize, [&](const uint32_t z) {
                for (uint32_t y = 0; y < kShapeSize; ++y)
                    for (uint32_t x = 0; x < kShapeSize; ++x) {
                        const glm::vec3 p = (glm::vec3{x, y, z} + 0.5f) / static_cast<float>(kShapeSize);
                        float perlinFbm = 0.0f;
                        float amplitude = 1.0f;
                        float total = 0.0f;
                        for (int octave = 0; octave < 4; ++octave) {
                            perlinFbm += perlin(p, 4 << octave) * amplitude;
                            total += amplitude;
                            amplitude *= 0.5f;
                        }
                        perlinFbm = perlinFbm / total * 0.5f + 0.5f;
                        const float w4 = at4(p);
                        const float w8 = at8(p);
                        const float w16 = at16(p);
                        // Perlin remapped by Worley: rounded, connected billows.
                        const float perlinWorley = std::clamp((perlinFbm - (w4 - 1.0f)) / (2.0f - w4), 0.0f, 1.0f);
                        const std::size_t at = ((z * kShapeSize + y) * kShapeSize + x) * 4;
                        texels[at + 0] = unorm(perlinWorley);
                        texels[at + 1] = unorm(w4);
                        texels[at + 2] = unorm(w8);
                        texels[at + 3] = unorm(w16);
                    }
            });
            return texels;
        }

        [[nodiscard]] std::vector<uint8_t> detailVolume() {
            std::vector<uint8_t> texels(kDetailSize * kDetailSize * kDetailSize * 4);
            const WorleyFbm at2{2, 51U}, at4{4, 67U}, at8{8, 79U};
            forEachSlice(kDetailSize, [&](const uint32_t z) {
                for (uint32_t y = 0; y < kDetailSize; ++y)
                    for (uint32_t x = 0; x < kDetailSize; ++x) {
                        const glm::vec3 p = (glm::vec3{x, y, z} + 0.5f) / static_cast<float>(kDetailSize);
                        const std::size_t at = ((z * kDetailSize + y) * kDetailSize + x) * 4;
                        texels[at + 0] = unorm(at2(p));
                        texels[at + 1] = unorm(at4(p));
                        texels[at + 2] = unorm(at8(p));
                        texels[at + 3] = 255;
                    }
            });
            return texels;
        }

        void barrier(vk::raii::CommandBuffer &commandBuffer, const vk::Image image,
                     const vk::ImageLayout oldLayout, const vk::ImageLayout newLayout,
                     const vk::PipelineStageFlags srcStage, const vk::AccessFlags srcAccess,
                     const vk::PipelineStageFlags dstStage, const vk::AccessFlags dstAccess,
                     const uint32_t baseMip = 0, const uint32_t mipCount = 1) {
            const vk::ImageMemoryBarrier imageBarrier{
                .srcAccessMask = srcAccess, .dstAccessMask = dstAccess,
                .oldLayout = oldLayout, .newLayout = newLayout,
                .srcQueueFamilyIndex = vk::QueueFamilyIgnored, .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
                .image = image,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, baseMip, mipCount, 0, 1},
            };
            commandBuffer.pipelineBarrier(srcStage, dstStage, vk::DependencyFlags{}, nullptr, nullptr, imageBarrier);
        }

        void beginLayerPass(vk::raii::CommandBuffer &commandBuffer, const vk::ImageView view, const vk::Extent2D extent) {
            vk::RenderingAttachmentInfo attachment;
            attachment.imageView = view;
            attachment.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
            attachment.loadOp = vk::AttachmentLoadOp::eDontCare;
            attachment.storeOp = vk::AttachmentStoreOp::eStore;
            vk::RenderingInfo info;
            info.renderArea = vk::Rect2D{{0, 0}, extent};
            info.layerCount = 1;
            info.colorAttachmentCount = 1;
            info.pColorAttachments = &attachment;
            commandBuffer.beginRendering(info);
            commandBuffer.setViewport(0, vk::Viewport(0.0f, 0.0f, static_cast<float>(extent.width),
                                                      static_cast<float>(extent.height), 0.0f, 1.0f));
            commandBuffer.setScissor(0, vk::Rect2D{{0, 0}, extent});
        }

        [[nodiscard]] vk::Extent2D half(const vk::Extent2D extent) {
            return {std::max(1u, (extent.width + 1) / 2), std::max(1u, (extent.height + 1) / 2)};
        }

        [[nodiscard]] vk::Extent2D quarter(const vk::Extent2D extent) {
            return half(half(extent));
        }

        // Push constants for the temporally reprojected passes (clouds, fog).
        // The sky, sky-map and fog-apply passes push only `params` (the first
        // 16 bytes of the same range), so the shared layout covers all five.
        struct TemporalPush {
            glm::vec4 params;   // xy: 1 / target size, z: frame counter, w: reset flag.
            glm::mat4 reproj;   // previous frame's world->clip, to reproject history.
        };
    }

    Atmosphere::Atmosphere(Device &device, const RenderPipeline &pipeline)
        : device_{device}, pipeline_{pipeline} {
        const auto sampler = [&](const vk::Filter filter, const vk::SamplerAddressMode u, const vk::SamplerAddressMode v,
                                 const vk::SamplerMipmapMode mips, const float maxLod) {
            return device_.getDevice().createSampler(vk::SamplerCreateInfo{
                .magFilter = filter, .minFilter = filter, .mipmapMode = mips,
                .addressModeU = u, .addressModeV = v, .addressModeW = u,
                .maxAnisotropy = 1.0f, .compareOp = vk::CompareOp::eNever,
                .minLod = 0.0f, .maxLod = maxLod, .borderColor = vk::BorderColor::eFloatOpaqueBlack,
            });
        };
        linearClamp_ = sampler(vk::Filter::eLinear, vk::SamplerAddressMode::eClampToEdge,
                               vk::SamplerAddressMode::eClampToEdge, vk::SamplerMipmapMode::eNearest, 0.0f);
        linearRepeat_ = sampler(vk::Filter::eLinear, vk::SamplerAddressMode::eRepeat,
                                vk::SamplerAddressMode::eRepeat, vk::SamplerMipmapMode::eNearest, 0.0f);
        depthSampler_ = sampler(vk::Filter::eNearest, vk::SamplerAddressMode::eClampToEdge,
                                vk::SamplerAddressMode::eClampToEdge, vk::SamplerMipmapMode::eNearest, 0.0f);
        // The sky map wraps around in longitude and clamps at the poles.
        skyMapSampler_ = sampler(vk::Filter::eLinear, vk::SamplerAddressMode::eRepeat,
                                 vk::SamplerAddressMode::eClampToEdge, vk::SamplerMipmapMode::eLinear, 16.0f);

        const std::array bindings{
            vk::DescriptorSetLayoutBinding{.binding = 0, .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                                           .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
            vk::DescriptorSetLayoutBinding{.binding = 1, .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                                           .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
            vk::DescriptorSetLayoutBinding{.binding = 2, .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                                           .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
            vk::DescriptorSetLayoutBinding{.binding = 3, .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                                           .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
            vk::DescriptorSetLayoutBinding{.binding = 4, .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                                           .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
            // Binding 5: the previous frame's clouds (temporal history for clouds.frag).
            vk::DescriptorSetLayoutBinding{.binding = 5, .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                                           .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
            // Binding 6: the previous frame's fog (temporal history for volumetric.frag).
            vk::DescriptorSetLayoutBinding{.binding = 6, .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                                           .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
        };
        setLayout_ = device_.getDevice().createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo{
            .bindingCount = static_cast<uint32_t>(bindings.size()), .pBindings = bindings.data()});
        const vk::DescriptorPoolSize poolSize{
            .type = vk::DescriptorType::eCombinedImageSampler,
            .descriptorCount = kSlots * static_cast<uint32_t>(bindings.size()),
        };
        pool_ = device_.getDevice().createDescriptorPool(vk::DescriptorPoolCreateInfo{
            .flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
            .maxSets = kSlots, .poolSizeCount = 1, .pPoolSizes = &poolSize,
        });

        createSkyMap();
        createNoise();
        createEmptyLayer();
        createPipelines();
    }

    Atmosphere::~Atmosphere() = default;

    void Atmosphere::createSkyMap() {
        skyMapMips_ = static_cast<uint32_t>(std::floor(std::log2(std::max(kSkyMapWidth, kSkyMapHeight)))) + 1;
        skyMap_ = device_.getDevice().createImage(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = kLayerFormat,
            .extent = {kSkyMapWidth, kSkyMapHeight, 1},
            .mipLevels = skyMapMips_,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled |
                     vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst,
            .sharingMode = vk::SharingMode::eExclusive,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        const vk::MemoryRequirements requirements = skyMap_.getMemoryRequirements();
        skyMapMemory_ = device_.getDevice().allocateMemory(vk::MemoryAllocateInfo{
            .allocationSize = requirements.size,
            .memoryTypeIndex = util::vulkan::findMemoryType(device_, requirements.memoryTypeBits,
                                                            vk::MemoryPropertyFlagBits::eDeviceLocal),
        });
        skyMap_.bindMemory(*skyMapMemory_, 0);
        const auto view = [&](const uint32_t mips) {
            return device_.getDevice().createImageView(vk::ImageViewCreateInfo{
                .image = *skyMap_, .viewType = vk::ImageViewType::e2D, .format = kLayerFormat,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, mips, 0, 1},
            });
        };
        skyMapView_ = view(skyMapMips_);
        skyMapTargetView_ = view(1);
    }

    void Atmosphere::uploadVolume(Image &target, const uint32_t size, const std::vector<uint8_t> &rgba) const {
        target.extent = vk::Extent2D{size, size};
        target.image = device_.getDevice().createImage(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e3D,
            .format = kNoiseFormat,
            .extent = {size, size, size},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
            .sharingMode = vk::SharingMode::eExclusive,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        const vk::MemoryRequirements requirements = target.image.getMemoryRequirements();
        target.memory = device_.getDevice().allocateMemory(vk::MemoryAllocateInfo{
            .allocationSize = requirements.size,
            .memoryTypeIndex = util::vulkan::findMemoryType(device_, requirements.memoryTypeBits,
                                                            vk::MemoryPropertyFlagBits::eDeviceLocal),
        });
        target.image.bindMemory(*target.memory, 0);
        target.view = device_.getDevice().createImageView(vk::ImageViewCreateInfo{
            .image = *target.image, .viewType = vk::ImageViewType::e3D, .format = kNoiseFormat,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        });

        auto staging = util::vulkan::createBuffer(
            device_, rgba.size(), vk::BufferUsageFlagBits::eTransferSrc,
            vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
        void *mapped = staging.memory.mapMemory(0, rgba.size());
        std::memcpy(mapped, rgba.data(), rgba.size());
        staging.memory.unmapMemory();

        const vk::raii::CommandPool pool = device_.getDevice().createCommandPool(vk::CommandPoolCreateInfo{
            .flags = vk::CommandPoolCreateFlagBits::eTransient,
            .queueFamilyIndex = device_.findGraphicsQueueFamilyIndex(),
        });
        vk::raii::CommandBuffer commandBuffer = std::move(device_.getDevice().allocateCommandBuffers(
            vk::CommandBufferAllocateInfo{.commandPool = *pool, .level = vk::CommandBufferLevel::ePrimary,
                                          .commandBufferCount = 1}).front());
        commandBuffer.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        barrier(commandBuffer, *target.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                vk::PipelineStageFlagBits::eTopOfPipe, vk::AccessFlagBits::eNone,
                vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite);
        commandBuffer.copyBufferToImage(*staging.buffer, *target.image, vk::ImageLayout::eTransferDstOptimal,
                                        vk::BufferImageCopy{
                                            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                            .imageExtent = {size, size, size},
                                        });
        barrier(commandBuffer, *target.image, vk::ImageLayout::eTransferDstOptimal,
                vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite,
                vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead);
        commandBuffer.end();
        const vk::CommandBuffer submitted = *commandBuffer;
        device_.getQueue().submit(vk::SubmitInfo{.commandBufferCount = 1, .pCommandBuffers = &submitted}, nullptr);
        device_.getQueue().waitIdle();
    }

    void Atmosphere::primeLayer(Image &image) const {
        // Clear a freshly created colour layer to (0,0,0,1) and leave it in
        // SHADER_READ_ONLY, so it is valid to sample before it is ever rendered.
        const vk::raii::CommandPool pool = device_.getDevice().createCommandPool(vk::CommandPoolCreateInfo{
            .flags = vk::CommandPoolCreateFlagBits::eTransient,
            .queueFamilyIndex = device_.findGraphicsQueueFamilyIndex(),
        });
        vk::raii::CommandBuffer commandBuffer = std::move(device_.getDevice().allocateCommandBuffers(
            vk::CommandBufferAllocateInfo{.commandPool = *pool, .level = vk::CommandBufferLevel::ePrimary,
                                          .commandBufferCount = 1}).front());
        commandBuffer.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        barrier(commandBuffer, *image.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                vk::PipelineStageFlagBits::eTopOfPipe, vk::AccessFlagBits::eNone,
                vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite);
        commandBuffer.clearColorImage(*image.image, vk::ImageLayout::eTransferDstOptimal,
                                      vk::ClearColorValue{std::array<float, 4>{0, 0, 0, 1}},
                                      vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1});
        barrier(commandBuffer, *image.image, vk::ImageLayout::eTransferDstOptimal,
                vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite,
                vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead);
        commandBuffer.end();
        const vk::CommandBuffer submitted = *commandBuffer;
        device_.getQueue().submit(vk::SubmitInfo{.commandBufferCount = 1, .pCommandBuffers = &submitted}, nullptr);
        device_.getQueue().waitIdle();
    }

    void Atmosphere::createEmptyLayer() {
        // createImage2D makes a colour-attachment-capable layer; a 1x1 one is
        // enough as an always-valid "no history" source (reset ignores it).
        emptyLayer_ = createImage2D({1, 1});
        primeLayer(emptyLayer_);
    }

    void Atmosphere::createNoise() {
        // Generated once per process; some tens of milliseconds.
        static const std::vector<uint8_t> shape = shapeVolume();
        static const std::vector<uint8_t> detail = detailVolume();
        uploadVolume(shapeNoise_, kShapeSize, shape);
        uploadVolume(detailNoise_, kDetailSize, detail);
    }

    vk::raii::Pipeline Atmosphere::buildPipeline(const char *fragment, const bool scene, const bool depthTest,
                                                 const bool fogBlend) const {
        const std::array stages{
            vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eVertex,
                                              .module = pipeline_.shaderModule("fullscreen.vert"), .pName = "main"},
            vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eFragment,
                                              .module = pipeline_.shaderModule(fragment), .pName = "main"},
        };
        const vk::PipelineVertexInputStateCreateInfo vertexInput{};
        constexpr vk::PipelineInputAssemblyStateCreateInfo inputAssembly{.topology = vk::PrimitiveTopology::eTriangleList};
        constexpr vk::PipelineViewportStateCreateInfo viewportState{.viewportCount = 1, .scissorCount = 1};
        vk::PipelineRasterizationStateCreateInfo rasterization;
        rasterization.polygonMode = vk::PolygonMode::eFill;
        rasterization.cullMode = vk::CullModeFlagBits::eNone;
        rasterization.lineWidth = 1.0f;
        constexpr vk::PipelineMultisampleStateCreateInfo multisample{.rasterizationSamples = vk::SampleCountFlagBits::e1};
        // The sky's triangle sits on the far plane: it only lands where the
        // depth was never written (LESS_OR_EQUAL against the clear of 1).
        vk::PipelineDepthStencilStateCreateInfo depthStencil{};
        depthStencil.depthTestEnable = depthTest;
        depthStencil.depthWriteEnable = false;
        depthStencil.depthCompareOp = vk::CompareOp::eLessOrEqual;
        const vk::PipelineColorBlendAttachmentState blend{
            .blendEnable = fogBlend,
            // scene * transmittance + scattered.
            .srcColorBlendFactor = vk::BlendFactor::eOne,
            .dstColorBlendFactor = vk::BlendFactor::eSrcAlpha,
            .colorBlendOp = vk::BlendOp::eAdd,
            .srcAlphaBlendFactor = vk::BlendFactor::eZero,
            .dstAlphaBlendFactor = vk::BlendFactor::eOne,
            .alphaBlendOp = vk::BlendOp::eAdd,
            .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                              vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
        };
        // The sky draws inside the opaque scene pass, which also has the
        // ambient target: it leaves that one untouched.
        const bool opaquePass = scene && !fogBlend;
        // The sky draws inside the opaque scene pass, which also has the
        // ambient and surface targets: it leaves both untouched.
        const std::array<vk::PipelineColorBlendAttachmentState, RenderPipeline::kOpaqueTargets> blends{
            blend, vk::PipelineColorBlendAttachmentState{.blendEnable = false, .colorWriteMask = {}},
            vk::PipelineColorBlendAttachmentState{.blendEnable = false, .colorWriteMask = {}}};
        const vk::PipelineColorBlendStateCreateInfo colorBlend{
            .attachmentCount = opaquePass ? RenderPipeline::kOpaqueTargets : 1u, .pAttachments = blends.data()};
        constexpr vk::DynamicState dynamicStates[]{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
        const vk::PipelineDynamicStateCreateInfo dynamic{
            .dynamicStateCount = static_cast<uint32_t>(std::size(dynamicStates)), .pDynamicStates = dynamicStates};
        static constexpr std::array<vk::Format, RenderPipeline::kOpaqueTargets> colorFormats{
            kLayerFormat, RenderPipeline::kAmbientFormat, RenderPipeline::kSurfaceFormat};
        vk::PipelineRenderingCreateInfo rendering;
        rendering.colorAttachmentCount = opaquePass ? RenderPipeline::kOpaqueTargets : 1u;
        rendering.pColorAttachmentFormats = colorFormats.data();
        // Passes inside the scene's rendering carry its depth attachment.
        if (scene)
            rendering.depthAttachmentFormat = pipeline_.getDepthFormat();

        vk::GraphicsPipelineCreateInfo createInfo;
        createInfo.pNext = &rendering;
        createInfo.stageCount = static_cast<uint32_t>(stages.size());
        createInfo.pStages = stages.data();
        createInfo.pVertexInputState = &vertexInput;
        createInfo.pInputAssemblyState = &inputAssembly;
        createInfo.pViewportState = &viewportState;
        createInfo.pRasterizationState = &rasterization;
        createInfo.pMultisampleState = &multisample;
        createInfo.pDepthStencilState = &depthStencil;
        createInfo.pColorBlendState = &colorBlend;
        createInfo.pDynamicState = &dynamic;
        createInfo.layout = *layout_;
        return device_.getDevice().createGraphicsPipeline(nullptr, createInfo);
    }

    void Atmosphere::createPipelines() {
        const std::array setLayouts{*pipeline_.getDescriptorSetLayout(), *setLayout_};
        // The range spans the temporal push (params + reproj matrix); passes
        // that only need `params` push just its first 16 bytes.
        const vk::PushConstantRange push{
            .stageFlags = vk::ShaderStageFlagBits::eFragment, .offset = 0, .size = sizeof(TemporalPush)};
        layout_ = device_.getDevice().createPipelineLayout(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = static_cast<uint32_t>(setLayouts.size()), .pSetLayouts = setLayouts.data(),
            .pushConstantRangeCount = 1, .pPushConstantRanges = &push,
        });
        skyMapPipeline_ = buildPipeline("sky_map.frag", false, false, false);
        cloudsPipeline_ = buildPipeline("clouds.frag", false, false, false);
        fogPipeline_ = buildPipeline("volumetric.frag", false, false, false);
        skyPipeline_ = buildPipeline("sky.frag", true, true, false);
        fogApplyPipeline_ = buildPipeline("volumetric_apply.frag", true, false, true);
        LOG_INFO("created atmosphere pipelines (sky map, clouds, sky, volumetric fog)");
    }

    Atmosphere::Image Atmosphere::createImage2D(const vk::Extent2D extent) const {
        Image result;
        result.extent = extent;
        result.image = device_.getDevice().createImage(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D, .format = kLayerFormat, .extent = {extent.width, extent.height, 1},
            .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            // Cleared before its first use (primeLayer).
            .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled |
                     vk::ImageUsageFlagBits::eTransferDst,
            .sharingMode = vk::SharingMode::eExclusive, .initialLayout = vk::ImageLayout::eUndefined,
        });
        const vk::MemoryRequirements requirements = result.image.getMemoryRequirements();
        result.memory = device_.getDevice().allocateMemory(vk::MemoryAllocateInfo{
            .allocationSize = requirements.size,
            .memoryTypeIndex = util::vulkan::findMemoryType(device_, requirements.memoryTypeBits,
                                                            vk::MemoryPropertyFlagBits::eDeviceLocal),
        });
        result.image.bindMemory(*result.memory, 0);
        result.view = device_.getDevice().createImageView(vk::ImageViewCreateInfo{
            .image = *result.image, .viewType = vk::ImageViewType::e2D, .format = kLayerFormat,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        });
        return result;
    }

    void Atmosphere::writeSlotSet(Slot &slot, const Image &historyClouds, const Image &historyFog) const {
        const std::array images{
            vk::DescriptorImageInfo{*depthSampler_, slot.depthView, vk::ImageLayout::eDepthStencilReadOnlyOptimal},
            vk::DescriptorImageInfo{*linearRepeat_, *shapeNoise_.view, vk::ImageLayout::eShaderReadOnlyOptimal},
            vk::DescriptorImageInfo{*linearRepeat_, *detailNoise_.view, vk::ImageLayout::eShaderReadOnlyOptimal},
            vk::DescriptorImageInfo{*linearClamp_, *slot.clouds.view, vk::ImageLayout::eShaderReadOnlyOptimal},
            vk::DescriptorImageInfo{*linearClamp_, *slot.fog.view, vk::ImageLayout::eShaderReadOnlyOptimal},
            // Bindings 5/6: the other slot's clouds/fog from last frame (or the
            // empty layer when there is no usable history this frame).
            vk::DescriptorImageInfo{*linearClamp_, *historyClouds.view, vk::ImageLayout::eShaderReadOnlyOptimal},
            vk::DescriptorImageInfo{*linearClamp_, *historyFog.view, vk::ImageLayout::eShaderReadOnlyOptimal},
        };
        std::array<vk::WriteDescriptorSet, images.size()> writes{};
        for (uint32_t binding = 0; binding < images.size(); ++binding)
            writes[binding] = vk::WriteDescriptorSet{
                .dstSet = *slot.set, .dstBinding = binding, .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &images[binding],
            };
        device_.getDevice().updateDescriptorSets(writes, {});
    }

    void Atmosphere::rebuildSlot(Slot &slot, const vk::Extent2D extent) {
        // The other slot's frame may still read this one's layers as its history.
        device_.getQueue().waitIdle();
        slot.set = nullptr;
        slot.extent = extent;
        // Clouds are quarter resolution (amortised over time); fog is half, or quarter.
        slot.clouds = createImage2D(quarter(extent));
        slot.fog = createImage2D(fogDivisor_ == 4 ? quarter(extent) : half(extent));
        // Both are bound whether or not this frame draws them (no fog, no
        // sky): they must hold something, in the layout they are read in.
        primeLayer(slot.clouds);
        primeLayer(slot.fog);
        const vk::DescriptorSetLayout layout = *setLayout_;
        auto sets = device_.getDevice().allocateDescriptorSets(vk::DescriptorSetAllocateInfo{
            .descriptorPool = *pool_, .descriptorSetCount = 1, .pSetLayouts = &layout});
        slot.set = std::move(sets.front());
    }

    void Atmosphere::setViewProjection(const glm::mat4 &viewProjection) {
        // This frame reprojects history with last frame's matrix.
        reprojViewProj_ = haveHistory_ ? prevViewProj_ : viewProjection;
        // Detect a camera cut from the change in the central view ray: the
        // inverse maps the near- and far-plane centres back to world space.
        const auto forwardOf = [](const glm::mat4 &vp) {
            const glm::mat4 inverse = glm::inverse(vp);
            const glm::vec4 nearPoint = inverse * glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
            const glm::vec4 farPoint = inverse * glm::vec4(0.0f, 0.0f, 1.0f, 1.0f);
            return glm::normalize(glm::vec3(farPoint) / farPoint.w - glm::vec3(nearPoint) / nearPoint.w);
        };
        // ~25 degrees in one frame is a jump, not a turn; drop the history.
        cameraCut_ = !haveHistory_ || glm::dot(forwardOf(prevViewProj_), forwardOf(viewProjection)) < 0.9f;
        prevViewProj_ = viewProjection;
        haveHistory_ = true;
    }

    void Atmosphere::prepare(const uint32_t /*slotIndex*/, const vk::Extent2D extent, const vk::ImageView depthView) {
        // The renderer may keep a single frame in flight, whose slot index
        // never changes: the history alternates on its own count instead.
        activeSlot_ = (activeSlot_ + 1) % kSlots;
        Slot &slot = slots_[activeSlot_];
        const vk::Extent2D fogExtent = fogDivisor_ == 4 ? quarter(extent) : half(extent);
        const bool rebuilt = !*slot.set || slot.extent != extent || slot.fog.extent != fogExtent;
        if (rebuilt)
            rebuildSlot(slot, extent);
        slot.depthView = depthView;

        // The other slot holds last frame's clouds and fog (slots alternate
        // between consecutive frames). It is usable as history only once it
        // has been rendered at this resolution; otherwise fall back to the
        // empty layer and retrace this frame.
        const Slot &partner = slots_[(activeSlot_ + 1) % kSlots];
        const bool partnerUsable = partner.extent.width == extent.width &&
                                   partner.extent.height == extent.height && partner.extent.width != 0;
        const Image &historyClouds = partnerUsable && partner.cloudsDrawn ? partner.clouds : emptyLayer_;
        const Image &historyFog = partnerUsable && partner.fogDrawn ? partner.fog : emptyLayer_;
        // Resizing one slot leaves the other's picture whole, so only the
        // partner's state matters here.
        slot.resetClouds = cameraCut_ || !partnerUsable || !partner.cloudsDrawn;
        slot.resetFog = cameraCut_ || !partnerUsable || !partner.fogDrawn;
        slot.cloudsDrawn = false;
        slot.fogDrawn = false;

        // The slot's last submission has signalled, so its set is free to be
        // fully rewritten (depth and the cross-slot history can both change).
        writeSlotSet(slot, historyClouds, historyFog);

        cameraCut_ = false;
        frameCounter_ += 1.0f;
    }

    void Atmosphere::bindSets(vk::raii::CommandBuffer &commandBuffer, const vk::DescriptorSet frameSet,
                              const Slot &slot) const {
        const std::array sets{frameSet, *slot.set};
        commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *layout_, 0, sets, {});
    }

    void Atmosphere::recordBeforeScene(vk::raii::CommandBuffer &commandBuffer, const uint32_t /*slotIndex*/,
                                       const vk::DescriptorSet frameSet, const SkySettings &sky) {
        Slot &slot = slots_[activeSlot_];

        // The sky map is only re-rendered when the sun, moon or atmosphere
        // move materially: lit materials keep sampling last frame's otherwise,
        // which saves the map's march and its mip-blit chain on steady skies.
        const auto normalizedOr = [](const glm::vec3 value, const glm::vec3 fallback) {
            const float length = glm::length(value);
            return length > 1.0e-8f ? value / length : fallback;
        };
        SkyMapSignature sig;
        sig.sunDirection = normalizedOr(sky.sunDirection, {0.0f, 1.0f, 0.0f});
        sig.sunIlluminance = std::max(sky.sunIlluminance, 0.0f);
        sig.moonDirection = normalizedOr(sky.moonDirection, {0.0f, -1.0f, 0.0f});
        sig.moonIlluminance = std::max(sky.moonIlluminance, 0.0f);
        sig.rayleigh = std::max(sky.rayleigh, 0.0f);
        sig.mie = std::max(sky.mie, 0.0f);
        sig.mieAnisotropy = sky.mieAnisotropy;
        sig.groundAlbedo = glm::clamp(sky.groundAlbedo, 0.0f, 1.0f);
        sig.ambientIntensity = std::max(sky.ambientIntensity, 0.0f);
        const auto scalarMoved = [](const float a, const float b) {
            return std::abs(a - b) > 1.0e-4f * (1.0f + std::max(std::abs(a), std::abs(b)));
        };
        // cos(0.25 degrees): a smaller sun/moon step is invisible on the map.
        constexpr float kDirCosine = 0.9999905f;
        const bool skyMapNeedsRender = !skyMapValid_ || !skyMapSignatureValid_ ||
            glm::dot(sig.sunDirection, skyMapSignature_.sunDirection) < kDirCosine ||
            glm::dot(sig.moonDirection, skyMapSignature_.moonDirection) < kDirCosine ||
            scalarMoved(sig.sunIlluminance, skyMapSignature_.sunIlluminance) ||
            scalarMoved(sig.moonIlluminance, skyMapSignature_.moonIlluminance) ||
            scalarMoved(sig.rayleigh, skyMapSignature_.rayleigh) ||
            scalarMoved(sig.mie, skyMapSignature_.mie) ||
            scalarMoved(sig.mieAnisotropy, skyMapSignature_.mieAnisotropy) ||
            scalarMoved(sig.groundAlbedo.r, skyMapSignature_.groundAlbedo.r) ||
            scalarMoved(sig.groundAlbedo.g, skyMapSignature_.groundAlbedo.g) ||
            scalarMoved(sig.groundAlbedo.b, skyMapSignature_.groundAlbedo.b) ||
            scalarMoved(sig.ambientIntensity, skyMapSignature_.ambientIntensity);

        // Last frame's samplers of the sky map, the clouds and the fog are
        // finished before they are drawn again (one queue, in order).
        if (!sky.enabled) {
            // A disabled sky invalidates the signature so re-enabling renders.
            skyMapSignatureValid_ = false;
            if (!skyMapValid_) {
                // Lit materials always sample it: black and valid.
                barrier(commandBuffer, *skyMap_, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                        vk::PipelineStageFlagBits::eTopOfPipe, vk::AccessFlagBits::eNone,
                        vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite, 0, skyMapMips_);
                commandBuffer.clearColorImage(*skyMap_, vk::ImageLayout::eTransferDstOptimal,
                                              vk::ClearColorValue{std::array<float, 4>{0, 0, 0, 1}},
                                              vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, skyMapMips_, 0, 1});
                barrier(commandBuffer, *skyMap_, vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite,
                        vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead, 0, skyMapMips_);
                skyMapValid_ = true;
            }
        } else if (skyMapNeedsRender) {
            // ---- Sky map, then its mip chain by linear blits.
            barrier(commandBuffer, *skyMap_, vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal,
                    vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eNone,
                    vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite, 0, 1);
            beginLayerPass(commandBuffer, *skyMapTargetView_, {kSkyMapWidth, kSkyMapHeight});
            commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *skyMapPipeline_);
            bindSets(commandBuffer, frameSet, slot);
            commandBuffer.draw(3, 1, 0, 0);
            commandBuffer.endRendering();
            barrier(commandBuffer, *skyMap_, vk::ImageLayout::eColorAttachmentOptimal, vk::ImageLayout::eTransferSrcOptimal,
                    vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite,
                    vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferRead, 0, 1);
            int32_t width = static_cast<int32_t>(kSkyMapWidth);
            int32_t height = static_cast<int32_t>(kSkyMapHeight);
            for (uint32_t mip = 1; mip < skyMapMips_; ++mip) {
                barrier(commandBuffer, *skyMap_, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                        vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eNone,
                        vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite, mip);
                const int32_t nextWidth = std::max(width / 2, 1);
                const int32_t nextHeight = std::max(height / 2, 1);
                commandBuffer.blitImage(*skyMap_, vk::ImageLayout::eTransferSrcOptimal, *skyMap_,
                                        vk::ImageLayout::eTransferDstOptimal,
                                        vk::ImageBlit{
                                            .srcSubresource = {vk::ImageAspectFlagBits::eColor, mip - 1, 0, 1},
                                            .srcOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{width, height, 1}},
                                            .dstSubresource = {vk::ImageAspectFlagBits::eColor, mip, 0, 1},
                                            .dstOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{nextWidth, nextHeight, 1}},
                                        },
                                        vk::Filter::eLinear);
                barrier(commandBuffer, *skyMap_, vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eTransferSrcOptimal,
                        vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite,
                        vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferRead, mip);
                width = nextWidth;
                height = nextHeight;
            }
            barrier(commandBuffer, *skyMap_, vk::ImageLayout::eTransferSrcOptimal, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferRead,
                    vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead, 0, skyMapMips_);
            skyMapValid_ = true;
            skyMapSignature_ = sig;
            skyMapSignatureValid_ = true;
        }

        // ---- Clouds (an empty layer when off: the sky still samples it).
        barrier(commandBuffer, *slot.clouds.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal,
                vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eNone,
                vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite);
        beginLayerPass(commandBuffer, *slot.clouds.view, slot.clouds.extent);
        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *cloudsPipeline_);
        bindSets(commandBuffer, frameSet, slot);
        commandBuffer.pushConstants<TemporalPush>(*layout_, vk::ShaderStageFlagBits::eFragment, 0,
            TemporalPush{
                .params = {1.0f / static_cast<float>(slot.clouds.extent.width),
                           1.0f / static_cast<float>(slot.clouds.extent.height),
                           frameCounter_, slot.resetClouds ? 1.0f : 0.0f},
                .reproj = reprojViewProj_,
            });
        commandBuffer.draw(3, 1, 0, 0);
        commandBuffer.endRendering();
        barrier(commandBuffer, *slot.clouds.image, vk::ImageLayout::eColorAttachmentOptimal,
                vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite,
                vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead);
        slot.cloudsDrawn = true;
    }

    void Atmosphere::recordSky(vk::raii::CommandBuffer &commandBuffer, const uint32_t /*slotIndex*/,
                               const vk::DescriptorSet frameSet, const vk::Extent2D extent) const {
        const Slot &slot = slots_[activeSlot_];
        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *skyPipeline_);
        bindSets(commandBuffer, frameSet, slot);
        commandBuffer.pushConstants<glm::vec4>(*layout_, vk::ShaderStageFlagBits::eFragment, 0,
            glm::vec4{1.0f / static_cast<float>(extent.width), 1.0f / static_cast<float>(extent.height), 0.0f, 0.0f});
        commandBuffer.draw(3, 1, 0, 0);
    }

    void Atmosphere::recordFog(vk::raii::CommandBuffer &commandBuffer, const uint32_t /*slotIndex*/,
                               const vk::DescriptorSet frameSet, const SkySettings &sky) {
        if (!fogEnabled(sky))
            return;
        Slot &slot = slots_[activeSlot_];
        barrier(commandBuffer, *slot.fog.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal,
                vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eNone,
                vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite);
        beginLayerPass(commandBuffer, *slot.fog.view, slot.fog.extent);
        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *fogPipeline_);
        bindSets(commandBuffer, frameSet, slot);
        commandBuffer.pushConstants<TemporalPush>(*layout_, vk::ShaderStageFlagBits::eFragment, 0,
            TemporalPush{
                .params = {1.0f / static_cast<float>(slot.fog.extent.width),
                           1.0f / static_cast<float>(slot.fog.extent.height),
                           frameCounter_, slot.resetFog ? 1.0f : 0.0f},
                .reproj = reprojViewProj_,
            });
        commandBuffer.draw(3, 1, 0, 0);
        commandBuffer.endRendering();
        barrier(commandBuffer, *slot.fog.image, vk::ImageLayout::eColorAttachmentOptimal,
                vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::AccessFlagBits::eColorAttachmentWrite,
                vk::PipelineStageFlagBits::eFragmentShader, vk::AccessFlagBits::eShaderRead);
        slot.fogDrawn = true;
    }

    void Atmosphere::recordFogApply(vk::raii::CommandBuffer &commandBuffer, const uint32_t /*slotIndex*/,
                                    const vk::DescriptorSet frameSet, const vk::Extent2D extent,
                                    const SkySettings &sky) const {
        if (!fogEnabled(sky))
            return;
        const Slot &slot = slots_[activeSlot_];
        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, *fogApplyPipeline_);
        bindSets(commandBuffer, frameSet, slot);
        commandBuffer.pushConstants<glm::vec4>(*layout_, vk::ShaderStageFlagBits::eFragment, 0,
            glm::vec4{1.0f / static_cast<float>(extent.width), 1.0f / static_cast<float>(extent.height), 0.0f, 0.0f});
        commandBuffer.draw(3, 1, 0, 0);
    }
}
