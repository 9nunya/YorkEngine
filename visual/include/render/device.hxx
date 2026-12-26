#ifndef YORK_DEVICE_HXX
#define YORK_DEVICE_HXX

#include <deque>

#include "vulkan_prelude.hxx"
#include "platform/window.hxx"

namespace york::render {
    class Device {
    public:
        explicit Device(const platform::Window &window);
        // Headless: no window, no surface, no swapchain. A graphics+compute
        // queue for offscreen and compute work (headless engine, ctest).
        Device();
        ~Device();
        Device(const Device &) = delete;
        Device(const Device &&) = delete;
        Device &operator=(const Device &) = delete;

        [[nodiscard]] inline vk::raii::PhysicalDevice getPhysicalDevice() const
            { return physicalDevice_; }
        // Waits for the GPU to finish, for whoever is about to go away. A GPU the
        // driver has reset has nothing left to finish: not an error here, where
        // throwing would end the program on the spot.
        void drain() const noexcept;
        [[nodiscard]] inline const vk::raii::Device &getDevice() const
            { return device_; }
        [[nodiscard]] inline vk::raii::Queue getQueue() const
            { return queue_; }
        [[nodiscard]] inline vk::raii::Queue getTransferQueue() const
            { return transferQueue_; }
        [[nodiscard]] inline const vk::raii::Context &getContext() const
            { return context_; }
        [[nodiscard]] inline const vk::raii::SurfaceKHR &getSurface() const
            { return surface_; }
        [[nodiscard]] inline const vk::raii::Instance &getInstance() const
            { return instance_; }
        // Only for a windowed device; throws on a headless one.
        [[nodiscard]] const platform::Window &getWindow() const;
        [[nodiscard]] bool isHeadless() const noexcept { return window_ == nullptr; }
        // Optional capabilities found on the device (enabled when present).
        struct Capabilities {
            uint32_t subgroupSize{0};
            bool subgroupArithmetic{false};
            bool subgroupBallot{false};
            bool subgroupShuffle{false};
            bool timelineSemaphore{false};
            float timestampPeriodNs{0.0f};
            bool timestampsOnCompute{false};
            uint32_t maxComputeSharedMemory{0};
            uint32_t maxComputeWorkGroupInvocations{0};
            // Storage images in formats beyond the core set (r8, rg8, ...):
            // StainAtlases keeps its wetness in R8 with it, RGBA8 without.
            bool storageImageExtendedFormats{false};
            // A different blend per colour attachment (StainAtlases' splat).
            bool independentBlend{false};
            // Indirect draws with a nonzero firstInstance: the fluid renderer
            // draws a GPU solver's liquids straight from its draw commands.
            bool drawIndirectFirstInstance{false};
            // Anisotropic filtering: the most taps a sampler may take, 1 when
            // the device has none.
            float maxSamplerAnisotropy{1.0f};
        };
        [[nodiscard]] const Capabilities &capabilities() const noexcept { return capabilities_; }
        // False until instance, surface, device, and queues all exist. Teardown
        // handlers must not call device functions after a failed initialization.
        [[nodiscard]] bool isInitialized() const noexcept { return initialized_; }

        [[nodiscard]] uint32_t findGraphicsQueueFamilyIndex() const;
        [[nodiscard]] uint32_t findTransferQueueFamilyIndex() const;

        [[nodiscard]] inline vk::raii::CommandPool &getTransientCommandPool()
            { return transientTransferPool_; }

        // A copy into a device-local resource, recorded for the graphics queue,
        // with the staging memory it reads.
        struct Upload {
            vk::raii::DeviceMemory memory{nullptr};
            vk::raii::Buffer buffer{nullptr};
            vk::raii::CommandPool pool{nullptr};
            vk::raii::CommandBuffer commands{nullptr};
            vk::raii::Fence fence{nullptr};
            vk::DeviceSize bytes{};
        };
        // Submits it and returns at once; the staging memory is kept until the
        // GPU has read it. The commands must end in a barrier for whoever uses
        // the resource next. Same thread rules as the graphics queue.
        void submitUpload(Upload upload);
        // Frees what finished uploads were holding. Once a frame.
        void collectUploads();

        // Initializes vulkan instance
        void initialize();

    private:
        // Returns required instance extensions for createInstance().
        [[nodiscard]] std::vector<const char *> getRequiredInstanceExtensions() const;

        [[nodiscard]] bool isDeviceSuitable(vk::raii::PhysicalDevice const &physicalDevice) const;
        [[nodiscard]] std::vector<const char *> requiredDeviceExtensions() const;
        void queryCapabilities();

        void pickPhysicalDevice();

        // Creates a vulkan instance
        void createInstance();

        void createLogicalDevice();

        // Useful transient command pool
        void createTransientCommandPool();

        vk::raii::Instance instance_ = nullptr;
        vk::raii::Context context_;
        vk::raii::SurfaceKHR surface_ = nullptr;
        vk::raii::DebugUtilsMessengerEXT messenger_ = nullptr;
        vk::raii::PhysicalDevice physicalDevice_ = nullptr;
        vk::raii::Device device_ = nullptr;
        vk::raii::Queue queue_ = nullptr;
        vk::raii::Queue transferQueue_ = nullptr;
        vk::raii::CommandPool transientTransferPool_ = nullptr;
        std::deque<Upload> uploads_;   // submitted, oldest first
        vk::DeviceSize uploadBytes_{};
        const platform::Window *window_{nullptr};
        Capabilities capabilities_;
        bool initialized_{};
        bool validationEnabled_{};
    };
}

#endif //YORK_DEVICE_HXX
