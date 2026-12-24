#ifndef YORK_TEXTURE_IMAGE_HXX
#define YORK_TEXTURE_IMAGE_HXX

#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "render/device.hxx"
#include "types/texture_data.hxx"
#include "types/texture_mips.hxx"

namespace york::render {
    class TextureImage {
    public:
        TextureImage(Device &device, const types::ImageData &imageData,
                     types::TextureColorSpace colorSpace = types::TextureColorSpace::Srgb,
                     bool normalMap = false);
        // The same, but its pixels are copied by copySome(), a part at a time;
        // `imageData` must outlive that, and nothing may sample it before.
        struct InParts {};
        TextureImage(Device &device, const types::ImageData &imageData,
                     types::TextureColorSpace colorSpace, bool normalMap, InParts);
        // Copies until `until` has passed; true once there is nothing left and
        // the image is on its way to the GPU.
        bool copySome(std::chrono::steady_clock::time_point until);
        TextureImage(const TextureImage &) = delete;
        TextureImage &operator=(const TextureImage &) = delete;
        TextureImage(TextureImage &&) = delete;
        TextureImage &operator=(TextureImage &&) = delete;

        [[nodiscard]] inline vk::ImageView view() const
            { return *imageView_; }
        [[nodiscard]] inline vk::Extent2D extent() const
            { return {.width = width_, .height = height_}; }
        [[nodiscard]] inline uint32_t mipLevels() const
            { return mipLevels_; }

    private:
        void createImage();
        void createImageView();
        void beginUpload(const types::ImageData &imageData);
        void submitUpload();

        // An upload whose pixels are still being copied to staging memory.
        struct Copying {
            std::shared_ptr<const types::TextureMips> made;
            std::vector<std::span<const uint8_t>> levels;
            std::vector<vk::BufferImageCopy> regions;
            vk::raii::DeviceMemory memory{nullptr};
            vk::raii::Buffer buffer{nullptr};
            uint8_t *mapped{};
            vk::DeviceSize bytes{};
            vk::DeviceSize written{};
            size_t level{};
            size_t offset{};   // in that level
        };

        Device &device_;
        const uint32_t width_;
        const uint32_t height_;
        const uint32_t mipLevels_;
        const vk::Format format_;
        const bool normalMap_;
        vk::raii::DeviceMemory memory_{nullptr};
        vk::raii::Image image_{nullptr};
        vk::raii::ImageView imageView_{nullptr};
        std::unique_ptr<Copying> copying_;
    };
}

#endif // YORK_TEXTURE_IMAGE_HXX
