#include "render/texture_image.hxx"

#include <system_error>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <array>
#include <atomic>
#include <memory>
#include <span>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include "types/texture_mips.hxx"
#include "util/vulkan.hxx"

namespace york::types {
    namespace {
        [[nodiscard]] float srgbToLinear(const float value) {
            return value <= 0.04045f ? value / 12.92f
                                     : std::pow((value + 0.055f) / 1.055f, 2.4f);
        }

        // Mip generation visits every texel of a 4K map: a table for the
        // 8-bit sRGB decode replaces ~50M pow() calls per image.
        [[nodiscard]] const std::array<float, 256> &srgbByteToLinearTable() {
            static const std::array<float, 256> table = [] {
                std::array<float, 256> t{};
                for (size_t i = 0; i < t.size(); ++i)
                    t[i] = srgbToLinear(static_cast<float>(i) / 255.0f);
                return t;
            }();
            return table;
        }

        [[nodiscard]] float linearToSrgb(const float value) {
            const float clamped = std::clamp(value, 0.0f, 1.0f);
            return clamped <= 0.0031308f ? clamped * 12.92f
                                         : 1.055f * std::pow(clamped, 1.0f / 2.4f) - 0.055f;
        }
    }

    TextureMips buildTextureMips(const ImageData &image, const TextureMipKind kind) {
        const bool srgb = kind == TextureMipKind::Srgb;
        const bool normalMap = kind == TextureMipKind::Normal;
        const auto mipLevels = static_cast<uint32_t>(std::bit_width(std::max(image.width, image.height)));
        TextureMips result;
        auto &levels = result.levels;
        levels.reserve(mipLevels);
        const auto &srgbTable = srgbByteToLinearTable();
        uint32_t sourceWidth = image.width;
        uint32_t sourceHeight = image.height;

        for (uint32_t level = 1; level < mipLevels; ++level) {
            const uint32_t targetWidth = std::max(1u, sourceWidth / 2);
            const uint32_t targetHeight = std::max(1u, sourceHeight / 2);
            const auto &source = levels.empty() ? image.rgbaPixels : levels.back();
            std::vector<uint8_t> target(static_cast<size_t>(targetWidth) * targetHeight * 4);

            for (uint32_t y = 0; y < targetHeight; ++y) {
                const uint32_t y0 = y * sourceHeight / targetHeight;
                const uint32_t y1 = std::max(y0 + 1, (y + 1) * sourceHeight / targetHeight);
                for (uint32_t x = 0; x < targetWidth; ++x) {
                    const uint32_t x0 = x * sourceWidth / targetWidth;
                    const uint32_t x1 = std::max(x0 + 1, (x + 1) * sourceWidth / targetWidth);
                    glm::vec3 normalSum{0.0f};
                    glm::vec3 colorSum{0.0f};
                    float alphaSum = 0.0f;
                    uint32_t samples = 0;
                    for (uint32_t sourceY = y0; sourceY < y1; ++sourceY) {
                        for (uint32_t sourceX = x0; sourceX < x1; ++sourceX) {
                            const size_t sourceOffset =
                                (static_cast<size_t>(sourceY) * sourceWidth + sourceX) * 4;
                            const glm::vec3 encoded{
                                source[sourceOffset] / 255.0f,
                                source[sourceOffset + 1] / 255.0f,
                                source[sourceOffset + 2] / 255.0f,
                            };
                            if (normalMap) {
                                normalSum += encoded * 2.0f - 1.0f;
                            } else {
                                colorSum += srgb
                                    ? glm::vec3{srgbTable[source[sourceOffset]],
                                                srgbTable[source[sourceOffset + 1]],
                                                srgbTable[source[sourceOffset + 2]]}
                                    : encoded;
                            }
                            alphaSum += source[sourceOffset + 3] / 255.0f;
                            ++samples;
                        }
                    }

                    glm::vec3 outputColor;
                    if (normalMap) {
                        const glm::vec3 average = normalSum / static_cast<float>(samples);
                        const glm::vec3 normal = glm::length(average) > 1.0e-6f
                            ? glm::normalize(average)
                            : glm::vec3{0.0f, 0.0f, 1.0f};
                        outputColor = normal * 0.5f + 0.5f;
                    } else {
                        outputColor = colorSum / static_cast<float>(samples);
                        if (srgb)
                            outputColor = {linearToSrgb(outputColor.r),
                                           linearToSrgb(outputColor.g),
                                           linearToSrgb(outputColor.b)};
                    }
                    const size_t targetOffset =
                        (static_cast<size_t>(y) * targetWidth + x) * 4;
                    target[targetOffset] = static_cast<uint8_t>(std::lround(outputColor.r * 255.0f));
                    target[targetOffset + 1] = static_cast<uint8_t>(std::lround(outputColor.g * 255.0f));
                    target[targetOffset + 2] = static_cast<uint8_t>(std::lround(outputColor.b * 255.0f));
                    target[targetOffset + 3] = static_cast<uint8_t>(std::lround(
                        alphaSum / static_cast<float>(samples) * 255.0f));
                }
            }

            levels.push_back(std::move(target));
            sourceWidth = targetWidth;
            sourceHeight = targetHeight;
        }
        return result;
    }

    void prepareTextureMips(VisualAssetBundle &bundle) {
        std::vector<std::pair<uint32_t, TextureMipKind>> wanted;
        const auto want = [&](const std::optional<uint32_t> texture, const TextureMipKind kind) {
            if (!texture || *texture >= bundle.textures.size())
                return;
            const uint32_t index = bundle.textures[*texture].imageIndex;
            if (index >= bundle.images.size())
                return;
            const ImageData &image = bundle.images[index];
            if (image.width == 0 || image.height == 0 || image.mips[static_cast<size_t>(kind)] ||
                image.rgbaPixels.size() != static_cast<size_t>(image.width) * image.height * 4)
                return;
            const std::pair entry{index, kind};
            if (std::ranges::find(wanted, entry) == wanted.end())
                wanted.push_back(entry);
        };
        for (const SceneMaterialData &material : bundle.materials) {
            want(material.baseColorTextureIndex, TextureMipKind::Srgb);
            want(material.metallicRoughnessTextureIndex, TextureMipKind::Linear);
            want(material.normalMapTextureIndex, TextureMipKind::Normal);
            want(material.occlusionTextureIndex, TextureMipKind::Linear);
            want(material.emissiveTextureIndex, TextureMipKind::Srgb);
        }
        if (wanted.empty())
            return;
        // A map has dozens of large images: a few threads share them, leaving
        // cores for the frames being drawn meanwhile.
        std::atomic<size_t> next{0};
        const auto work = [&] {
            try {
                for (size_t i = next++; i < wanted.size(); i = next++) {
                    const auto [index, kind] = wanted[i];
                    ImageData &image = bundle.images[index];
                    image.mips[static_cast<size_t>(kind)] =
                        std::make_shared<const TextureMips>(buildTextureMips(image, kind));
                }
            } catch (...) {
                // What is missing the upload makes itself, or reports.
            }
        };
        const size_t helpers = std::min<size_t>(
            {wanted.size() - 1, 3, std::max(1u, std::thread::hardware_concurrency() / 3)});
        std::vector<std::thread> threads;
        threads.reserve(helpers);
        try {
            for (size_t i = 0; i < helpers; ++i)
                threads.emplace_back(work);
        } catch (...) {
            // No thread to be had, or no memory for one: the ones there are do the
            // rest. Nothing may leave here before they are joined.
        }
        work();
        for (std::thread &thread : threads)
            thread.join();
    }
}

namespace york::render {
    TextureImage::TextureImage(Device &device,
                               const types::ImageData &imageData,
                               const types::TextureColorSpace colorSpace,
                               const bool normalMap)
        : TextureImage{device, imageData, colorSpace, normalMap, InParts{}} {
        copySome(std::chrono::steady_clock::time_point::max());
    }

    TextureImage::TextureImage(Device &device,
                               const types::ImageData &imageData,
                               const types::TextureColorSpace colorSpace,
                               const bool normalMap,
                               InParts)
        : device_{device}, width_{imageData.width}, height_{imageData.height},
          mipLevels_{static_cast<uint32_t>(
              std::bit_width(std::max(imageData.width, imageData.height)))},
          format_{colorSpace == types::TextureColorSpace::Srgb
                      ? vk::Format::eR8G8B8A8Srgb
                      : vk::Format::eR8G8B8A8Unorm},
          normalMap_{normalMap} {
        if (width_ == 0 || height_ == 0)
            throw std::invalid_argument("texture dimensions must be non-zero");
        if (width_ > device_.getPhysicalDevice().getProperties().limits.maxImageDimension2D ||
            height_ > device_.getPhysicalDevice().getProperties().limits.maxImageDimension2D)
            throw std::length_error("texture dimensions exceed the device's 2D image limit");
        const uint64_t pixelBytes = static_cast<uint64_t>(width_) * height_ * 4;
        if (pixelBytes > std::numeric_limits<size_t>::max() ||
            imageData.rgbaPixels.size() != pixelBytes)
            throw std::invalid_argument("texture RGBA byte count does not match its dimensions");

        const auto formatProperties = device_.getPhysicalDevice().getFormatProperties(format_);
        constexpr vk::FormatFeatureFlags requiredFeatures =
            vk::FormatFeatureFlagBits::eSampledImage | vk::FormatFeatureFlagBits::eTransferDst;
        if ((formatProperties.optimalTilingFeatures & requiredFeatures) != requiredFeatures)
            throw std::runtime_error("device does not support the requested sampled RGBA texture format");

        createImage();
        beginUpload(imageData);
        createImageView();
    }

    void TextureImage::createImage() {
        const vk::ImageCreateInfo createInfo{
            .imageType = vk::ImageType::e2D,
            .format = format_,
            .extent = {width_, height_, 1},
            .mipLevels = mipLevels_,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
            .sharingMode = vk::SharingMode::eExclusive,
            .initialLayout = vk::ImageLayout::eUndefined,
        };
        image_ = device_.getDevice().createImage(createInfo);

        const vk::MemoryRequirements requirements = image_.getMemoryRequirements();
        const vk::MemoryAllocateInfo allocateInfo{
            .allocationSize = requirements.size,
            .memoryTypeIndex = util::vulkan::findMemoryType(
                device_, requirements.memoryTypeBits, vk::MemoryPropertyFlagBits::eDeviceLocal),
        };
        memory_ = device_.getDevice().allocateMemory(allocateInfo);
        image_.bindMemory(*memory_, 0);
    }

    void TextureImage::beginUpload(const types::ImageData &imageData) {
        auto copying = std::make_unique<Copying>();
        const types::TextureMipKind kind = types::mipKind(
            format_ == vk::Format::eR8G8B8A8Srgb ? types::TextureColorSpace::Srgb : types::TextureColorSpace::Linear,
            normalMap_);
        std::shared_ptr<const types::TextureMips> made = imageData.mips[static_cast<size_t>(kind)];
        if (!made)
            made = std::make_shared<const types::TextureMips>(types::buildTextureMips(imageData, kind));
        std::vector<std::span<const uint8_t>> mipChain{imageData.rgbaPixels};
        mipChain.insert(mipChain.end(), made->levels.begin(), made->levels.end());
        std::vector<vk::BufferImageCopy> copyRegions;
        copyRegions.reserve(mipChain.size());
        vk::DeviceSize totalByteCount = 0;
        uint32_t mipWidth = width_;
        uint32_t mipHeight = height_;
        for (uint32_t level = 0; level < mipLevels_; ++level) {
            copyRegions.push_back(vk::BufferImageCopy{
                .bufferOffset = totalByteCount,
                .bufferRowLength = 0,
                .bufferImageHeight = 0,
                .imageSubresource = {
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .mipLevel = level,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
                .imageOffset = {0, 0, 0},
                .imageExtent = {mipWidth, mipHeight, 1},
            });
            totalByteCount += mipChain[level].size();
            mipWidth = std::max(1u, mipWidth / 2);
            mipHeight = std::max(1u, mipHeight / 2);
        }

        auto staging = util::vulkan::createBuffer(
            device_, totalByteCount,
            vk::BufferUsageFlagBits::eTransferSrc,
            vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
        copying->mapped = static_cast<uint8_t *>(staging.memory.mapMemory(0, totalByteCount));
        copying->memory = std::move(staging.memory);
        copying->buffer = std::move(staging.buffer);
        copying->made = std::move(made);
        copying->levels = std::move(mipChain);
        copying->regions = std::move(copyRegions);
        copying->bytes = totalByteCount;
        copying_ = std::move(copying);
    }

    bool TextureImage::copySome(const std::chrono::steady_clock::time_point until) {
        if (!copying_)
            return true;
        Copying &copying = *copying_;
        constexpr size_t kPart = 1u << 20;
        while (copying.level < copying.levels.size()) {
            const std::span<const uint8_t> level = copying.levels[copying.level];
            const size_t part = std::min(kPart, level.size() - copying.offset);
            std::memcpy(copying.mapped + copying.written, level.data() + copying.offset, part);
            copying.written += part;
            copying.offset += part;
            if (copying.offset == level.size()) {
                ++copying.level;
                copying.offset = 0;
            }
            if (copying.level < copying.levels.size() && std::chrono::steady_clock::now() >= until)
                return false;
        }
        submitUpload();
        copying_.reset();
        return true;
    }

    void TextureImage::submitUpload() {
        Copying &copying = *copying_;
        copying.memory.unmapMemory();

        const vk::CommandPoolCreateInfo poolInfo{
            .flags = vk::CommandPoolCreateFlagBits::eTransient,
            .queueFamilyIndex = device_.findGraphicsQueueFamilyIndex(),
        };
        vk::raii::CommandPool commandPool = device_.getDevice().createCommandPool(poolInfo);
        const vk::CommandBufferAllocateInfo allocateInfo{
            .commandPool = *commandPool,
            .level = vk::CommandBufferLevel::ePrimary,
            .commandBufferCount = 1,
        };
        vk::raii::CommandBuffer commandBuffer =
            std::move(device_.getDevice().allocateCommandBuffers(allocateInfo).front());

        commandBuffer.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        const vk::ImageMemoryBarrier toTransfer{
            .srcAccessMask = vk::AccessFlagBits::eNone,
            .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .srcQueueFamilyIndex = vk::QueueFamilyIgnored,
            .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
            .image = *image_,
            .subresourceRange = {
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .baseMipLevel = 0,
                .levelCount = mipLevels_,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        };
        commandBuffer.pipelineBarrier(
            vk::PipelineStageFlagBits::eTopOfPipe,
            vk::PipelineStageFlagBits::eTransfer,
            vk::DependencyFlags{}, nullptr, nullptr, toTransfer);
        commandBuffer.copyBufferToImage(
            *copying.buffer, *image_, vk::ImageLayout::eTransferDstOptimal, copying.regions);

        const vk::ImageMemoryBarrier toShaderRead{
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = vk::AccessFlagBits::eShaderRead,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .srcQueueFamilyIndex = vk::QueueFamilyIgnored,
            .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
            .image = *image_,
            .subresourceRange = {
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .baseMipLevel = 0,
                .levelCount = mipLevels_,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        };
        commandBuffer.pipelineBarrier(
            vk::PipelineStageFlagBits::eTransfer,
            vk::PipelineStageFlagBits::eFragmentShader,
            vk::DependencyFlags{}, nullptr, nullptr, toShaderRead);
        commandBuffer.end();

        // Later submissions to this queue wait on the barrier above, so nobody
        // has to stand here until the GPU is done.
        device_.submitUpload({
            .memory = std::move(copying.memory),
            .buffer = std::move(copying.buffer),
            .pool = std::move(commandPool),
            .commands = std::move(commandBuffer),
            .bytes = copying.bytes,
        });
    }

    void TextureImage::createImageView() {
        const vk::ImageViewCreateInfo createInfo{
            .image = *image_,
            .viewType = vk::ImageViewType::e2D,
            .format = format_,
            .components = {
                .r = vk::ComponentSwizzle::eIdentity,
                .g = vk::ComponentSwizzle::eIdentity,
                .b = vk::ComponentSwizzle::eIdentity,
                .a = vk::ComponentSwizzle::eIdentity,
            },
            .subresourceRange = {
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .baseMipLevel = 0,
                .levelCount = mipLevels_,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        };
        imageView_ = device_.getDevice().createImageView(createInfo);
    }
}
