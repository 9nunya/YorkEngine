#include "render/device.hxx"
#include <utility>
#include <cstdio>
#include <atomic>
#include <cstdlib>
#include <limits>
#include <iostream>
#include <map>
#include <string_view>
#include <vector>

#include "render/gpu_markers.hxx"
#include "util/logger.hxx"
#include "render/vulkan_loader.hxx"

const std::vector<char const *> validationLayers = {
    "VK_LAYER_KHRONOS_validation",
};

#ifdef NDEBUG
constexpr bool enableValidationLayers = false;
#else
constexpr bool enableValidationLayers = true;
#endif

static VKAPI_ATTR vk::Bool32 VKAPI_CALL debugCallback(const vk::DebugUtilsMessageSeverityFlagBitsEXT severity,
                                                      const vk::DebugUtilsMessageTypeFlagsEXT type,
                                                      const vk::DebugUtilsMessengerCallbackDataEXT *pCallbackData,
                                                      void *pUserData) {
    if (severity == vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning ||
        severity == vk::DebugUtilsMessageSeverityFlagBitsEXT::eError)
        std::cerr << "validation layer: type " << to_string(type) << " msg: " << pCallbackData->pMessage << std::endl;

    return vk::False;
}

#if defined(__APPLE__)
static bool offersPortabilityEnumeration(const vk::raii::Context &context) {
    for (const auto &extension : context.enumerateInstanceExtensionProperties())
        if (std::string_view{extension.extensionName} == VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)
            return true;
    return false;
}
#endif

namespace york::render {
    Device::Device(const platform::Window &window)
        : context_{requireVulkanProcAddr()}, window_{&window} {}

    Device::Device()
        : context_{requireVulkanProcAddr()} {}

    const platform::Window &Device::getWindow() const {
        if (window_ == nullptr)
            throw std::logic_error("a headless device has no window");
        return *window_;
    }

    Device::~Device() {
        if (!uploads_.empty())
            drain();
    }

    void Device::drain() const noexcept {
        if (!initialized_)
            return;
        try {
            device_.waitIdle();
        } catch (const std::exception &error) {
            LOG_WARN("the GPU could not be waited for: {}", error.what());
        }
    }

    void Device::submitUpload(Upload upload) {
        // Staging is as large as what it carries: no more than this at a time.
        constexpr vk::DeviceSize kMostInFlight = 192ull << 20;
        collectUploads();
        while (!uploads_.empty() && uploadBytes_ + upload.bytes > kMostInFlight) {
            (void)device_.waitForFences(*uploads_.front().fence, true, std::numeric_limits<uint64_t>::max());
            collectUploads();
        }
        upload.fence = device_.createFence({});
        const vk::CommandBuffer commands = *upload.commands;
        queue_.submit(vk::SubmitInfo{.commandBufferCount = 1, .pCommandBuffers = &commands}, *upload.fence);
        uploadBytes_ += upload.bytes;
        uploads_.push_back(std::move(upload));
    }

    void Device::collectUploads() {
        while (!uploads_.empty() && uploads_.front().fence.getStatus() == vk::Result::eSuccess) {
            uploadBytes_ -= uploads_.front().bytes;
            uploads_.pop_front();
        }
    }

    std::vector<const char *> Device::getRequiredInstanceExtensions() const {
        std::vector<const char *> extensions;
        if (window_ != nullptr) {
            uint32_t glfwExtensionCount = 0;
            const char **glfwExtensions = glfwGetRequiredInstanceExtensions(&glfwExtensionCount);
            extensions.assign(glfwExtensions, glfwExtensions + glfwExtensionCount);
        }
        if (validationEnabled_)
            extensions.push_back(vk::EXTDebugUtilsExtensionName);

#if defined(__APPLE__)
        // MoltenVK is a portability implementation, so behind a Vulkan loader
        // the portability enumeration extension has to be part of the
        // instance. It is the loader's own: MoltenVK loaded directly, as built
        // games do, neither has nor needs it.
        if (offersPortabilityEnumeration(context_))
            extensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
#endif

        return extensions;
    }

    std::vector<const char *> Device::requiredDeviceExtensions() const {
        std::vector<const char *> extensions;
        if (window_ != nullptr)
            extensions.push_back(vk::KHRSwapchainExtensionName);
#if defined(__APPLE__)
        extensions.push_back(VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME);
#endif
        return extensions;
    }

    bool Device::isDeviceSuitable(vk::raii::PhysicalDevice const &physicalDevice) const {
        // Check if the physicalDevice supports the Vulkan 1.3 API version
        bool supportsVulkan1_3 = physicalDevice.getProperties().apiVersion >= vk::ApiVersion13;

        // Check if any of the queue families support graphics operations
        auto queueFamilies = physicalDevice.getQueueFamilyProperties();
        bool supportsGraphics = std::ranges::any_of(queueFamilies, [](auto const &qfp) {
            return !!(qfp.queueFlags & vk::QueueFlagBits::eGraphics);
        });

        // Check if all required physicalDevice extensions are available
        auto availableDeviceExtensions = physicalDevice.enumerateDeviceExtensionProperties();
        const auto required = requiredDeviceExtensions();
        bool supportsAllRequiredExtensions =
                std::ranges::all_of(required,
                                    [&availableDeviceExtensions](auto const &requiredDeviceExtension) {
                                        return std::ranges::any_of(availableDeviceExtensions,
                                                                   [requiredDeviceExtension](
                                                               auto const &availableDeviceExtension) {
                                                                       return strcmp(
                                                                                   availableDeviceExtension.
                                                                                   extensionName,
                                                                                   requiredDeviceExtension) == 0;
                                                                   });
                                    });

        // Check if the physicalDevice supports the required features (shader draw parameters, dynamic rendering and extended dynamic state)
        auto features = physicalDevice.template getFeatures2<vk::PhysicalDeviceFeatures2,
            vk::PhysicalDeviceVulkan11Features,
            vk::PhysicalDeviceVulkan13Features,
            vk::PhysicalDeviceExtendedDynamicStateFeaturesEXT>();
        bool supportsRequiredFeatures = features.template get<vk::PhysicalDeviceVulkan11Features>().shaderDrawParameters
                                        &&
                                        features.template get<vk::PhysicalDeviceVulkan13Features>().dynamicRendering &&
                                        features.template get<vk::PhysicalDeviceExtendedDynamicStateFeaturesEXT>().
                                        extendedDynamicState;

        LOG_DEBUG(
            "supports vulkan1.3: {}, supports graphics: {}, supports required exts: {}, supports required features: {}",
            supportsVulkan1_3, supportsGraphics, supportsAllRequiredExtensions, supportsRequiredFeatures);

        // Return true if the physicalDevice meets all the criteria
        return supportsVulkan1_3 && supportsGraphics && supportsAllRequiredExtensions && supportsRequiredFeatures;
    }

    namespace {
        PFN_vkCreateGraphicsPipelines createGraphicsPipelines{};
        PFN_vkCreateComputePipelines createComputePipelines{};
        std::atomic<int> pipelinesTraced{};

        void traceLine(const char *what, const int n, const char *state) {
            std::fprintf(stderr, "[pipeline] %s %d %s\n", what, n, state);
            std::fflush(stderr);
        }

        VKAPI_ATTR VkResult VKAPI_CALL tracedGraphics(const VkDevice device, const VkPipelineCache cache,
                                                      const uint32_t count, const VkGraphicsPipelineCreateInfo *infos,
                                                      const VkAllocationCallbacks *callbacks, VkPipeline *out) {
            const int n = ++pipelinesTraced;
            traceLine("graphics", n, "start");
            const VkResult result = createGraphicsPipelines(device, cache, count, infos, callbacks, out);
            traceLine("graphics", n, "made");
            return result;
        }

        VKAPI_ATTR VkResult VKAPI_CALL tracedCompute(const VkDevice device, const VkPipelineCache cache,
                                                     const uint32_t count, const VkComputePipelineCreateInfo *infos,
                                                     const VkAllocationCallbacks *callbacks, VkPipeline *out) {
            const int n = ++pipelinesTraced;
            traceLine("compute", n, "start");
            const VkResult result = createComputePipelines(device, cache, count, infos, callbacks, out);
            traceLine("compute", n, "made");
            return result;
        }

        void tracePipelines(const vk::raii::Device &device) {
            auto *table = const_cast<vk::raii::detail::DeviceDispatcher *>(device.getDispatcher());
            createGraphicsPipelines = std::exchange(table->vkCreateGraphicsPipelines, &tracedGraphics);
            createComputePipelines = std::exchange(table->vkCreateComputePipelines, &tracedCompute);
        }
    }

    void Device::pickPhysicalDevice() {
        const auto physicalDevices = instance_.enumeratePhysicalDevices();
        if (physicalDevices.empty())
            throw std::runtime_error("No video cards with vulkan support!");

        std::multimap<int, vk::raii::PhysicalDevice> candidates;

        // Score all physical devices by properties and features. No devices without shaders
        // in my engine, GTFO. Also checks if they are "suitable" by calling isDeviceSuitable.
        for (const auto &pd: physicalDevices) {
            const auto deviceProperties = pd.getProperties();
            uint32_t score = 0;

            if (deviceProperties.deviceType == vk::PhysicalDeviceType::eDiscreteGpu) score += 1000;
            score += deviceProperties.limits.maxImageDimension2D;
            // YORK_GPU: part of the name of the one to use, where there are several.
            if (const char *wanted = std::getenv("YORK_GPU"); wanted != nullptr && *wanted &&
                std::string_view{deviceProperties.deviceName.data()}.find(wanted) != std::string_view::npos)
                score += 1000000;
            if (!isDeviceSuitable(pd)) continue;

            candidates.insert(std::make_pair(score, pd));
        }

        if (!candidates.empty() && candidates.rbegin()->first > 0) {
            physicalDevice_ = candidates.rbegin()->second;
            LOG_INFO("selected device: {}", physicalDevice_.getProperties().deviceName.data());
        } else
            throw std::runtime_error("No video cards suitable!");
    }

    void Device::createInstance() {
        vk::ApplicationInfo ai;
        ai.pApplicationName = "YorkEngine";
        ai.applicationVersion = VK_MAKE_VERSION(1, 4, 0);
        ai.pEngineName = "YorkEngine";
        ai.apiVersion = VK_MAKE_VERSION(1, 3, 0);

        // Validation is a development aid, not a runtime requirement. Ask for it
        // in debug builds, but fall back cleanly when the host has no layer
        // installed instead of refusing to start the game.
        std::vector<char const *> requiredLayers;
        if (enableValidationLayers)
            requiredLayers.assign(validationLayers.begin(), validationLayers.end());

        const auto layerProperties = context_.enumerateInstanceLayerProperties();
        const auto unsupportedLayerIt = std::ranges::find_if(requiredLayers,
                                                             [&layerProperties](auto const &requiredLayer) {
                                                                 return std::ranges::none_of(layerProperties,
                                                                     [requiredLayer](auto const &layerProperty) {
                                                                         return strcmp(layerProperty.layerName,
                                                                                      requiredLayer) == 0;
                                                                     });
                                                             });
        validationEnabled_ = !requiredLayers.empty() && unsupportedLayerIt == requiredLayers.end();
        if (unsupportedLayerIt != requiredLayers.end()) {
            std::cerr << "warning: " << *unsupportedLayerIt
                      << " is unavailable; continuing without Vulkan validation\n";
            requiredLayers.clear();
        }

        auto requiredExtensions = getRequiredInstanceExtensions();

        auto extProps = context_.enumerateInstanceExtensionProperties();
        const auto unsupportedPropertyIt =
                std::ranges::find_if(requiredExtensions,
                                     [&extProps](auto const &requiredExtension) {
                                         return std::ranges::none_of(extProps,
                                                                     [requiredExtension
                                                                     ](auto const &extensionProperty) {
                                                                         return strcmp(extensionProperty.extensionName,
                                                                                       requiredExtension) == 0;
                                                                     });
                                     });
        if (unsupportedPropertyIt != requiredExtensions.end())
            throw std::runtime_error("Required extension not supported: " + std::string(*unsupportedPropertyIt));

        vk::InstanceCreateInfo ci;
        ci.pApplicationInfo = &ai;

#if defined(__APPLE__)
        // MoltenVK exposes portability devices only when the portability
        // enumeration extension is enabled together with this create flag.
        if (offersPortabilityEnumeration(context_))
            ci.flags |= vk::InstanceCreateFlagBits::eEnumeratePortabilityKHR;
#endif
        ci.enabledExtensionCount = requiredExtensions.size();
        ci.ppEnabledExtensionNames = requiredExtensions.data();
        ci.enabledLayerCount = static_cast<uint32_t>(requiredLayers.size());
        ci.ppEnabledLayerNames = requiredLayers.empty() ? nullptr : requiredLayers.data();

        instance_ = vk::raii::Instance(context_, ci);
    }

    uint32_t Device::findGraphicsQueueFamilyIndex() const {
        // find the index of the first queue family that supports graphics
        const std::vector<vk::QueueFamilyProperties> queueFamilyProperties = physicalDevice_.getQueueFamilyProperties();

        // Graphics queues must also take compute (the fluid and soft-body
        // simulations dispatch on the same queue), and present when windowed.
        constexpr auto wanted = vk::QueueFlagBits::eGraphics | vk::QueueFlagBits::eCompute;
        for (uint32_t i = 0; i < queueFamilyProperties.size(); i++)
            if ((queueFamilyProperties[i].queueFlags & wanted) == wanted &&
                    (window_ == nullptr || physicalDevice_.getSurfaceSupportKHR(i, *surface_)))
                    return i;
        return ~0;
    }

    uint32_t Device::findTransferQueueFamilyIndex() const {
        const std::vector<vk::QueueFamilyProperties> queueFamilyProperties = physicalDevice_.getQueueFamilyProperties();
        // Prefer a dedicated transfer family, but also recognize that graphics
        // queues support transfer commands even when the transfer bit is not
        // reported independently.
        for (uint32_t i = 0; i < queueFamilyProperties.size(); ++i)
            if ((queueFamilyProperties[i].queueFlags & vk::QueueFlagBits::eTransfer) &&
                !(queueFamilyProperties[i].queueFlags & vk::QueueFlagBits::eGraphics))
                return i;
        for (uint32_t i = 0; i < queueFamilyProperties.size(); ++i)
            if (queueFamilyProperties[i].queueFlags & vk::QueueFlagBits::eTransfer)
                return i;
        for (uint32_t i = 0; i < queueFamilyProperties.size(); ++i)
            if (queueFamilyProperties[i].queueFlags & vk::QueueFlagBits::eGraphics)
                return i;
        throw std::runtime_error("Could not find a queue family that supports buffer and image transfers");
    }

    void Device::createLogicalDevice() {
        // find the index of the first queue family that supports graphics
        std::vector<vk::QueueFamilyProperties> queueFamilyProperties = physicalDevice_.getQueueFamilyProperties();

        // get the first index into queueFamilyProperties which supports both graphics and present
        uint32_t gQueueIndex = findGraphicsQueueFamilyIndex();
        if (gQueueIndex == ~0)
            throw std::runtime_error("Could not find a queue for graphics and present -> terminating");

        // query for Vulkan 1.3 features
        vk::StructureChain<vk::PhysicalDeviceFeatures2,
                    vk::PhysicalDeviceVulkan11Features,
                    vk::PhysicalDeviceVulkan13Features,
                    vk::PhysicalDevicePortabilitySubsetFeaturesKHR,
                    vk::PhysicalDeviceExtendedDynamicStateFeaturesEXT>
                featureChain = {
                    {}, // vk::PhysicalDeviceFeatures2
                    {.shaderDrawParameters = true}, // vk::PhysicalDeviceVulkan11Features
                    {.dynamicRendering = true}, // vk::PhysicalDeviceVulkan13Features,
                    {},
                    {.extendedDynamicState = true} // vk::PhysicalDeviceExtendedDynamicStateFeaturesEXT
                };

        // Create every queue family used by the renderer. A discrete transfer
        // family is optional; when one exists it also needs a queue-create
        // record before vkGetDeviceQueue may retrieve it.
        constexpr float queuePriority = 0.5f;
        const uint32_t transferQueueIndex = findTransferQueueFamilyIndex();
        std::vector<vk::DeviceQueueCreateInfo> queueCreateInfos;
        queueCreateInfos.push_back(vk::DeviceQueueCreateInfo{
            .queueFamilyIndex = gQueueIndex,
            .queueCount = 1,
            .pQueuePriorities = &queuePriority,
        });
        if (transferQueueIndex != gQueueIndex)
            queueCreateInfos.push_back(vk::DeviceQueueCreateInfo{
                .queueFamilyIndex = transferQueueIndex,
                .queueCount = 1,
                .pQueuePriorities = &queuePriority,
            });
        // Timeline semaphores let compute readbacks be polled without a fence
        // per slot; enabled when present (core in 1.2, MoltenVK has them).
        featureChain.get<vk::PhysicalDeviceFeatures2>().features.shaderStorageImageExtendedFormats =
            capabilities_.storageImageExtendedFormats;
        featureChain.get<vk::PhysicalDeviceFeatures2>().features.independentBlend = capabilities_.independentBlend;
        featureChain.get<vk::PhysicalDeviceFeatures2>().features.drawIndirectFirstInstance =
            capabilities_.drawIndirectFirstInstance;
        featureChain.get<vk::PhysicalDeviceFeatures2>().features.samplerAnisotropy =
            capabilities_.maxSamplerAnisotropy > 1.0f;
        // Reads and writes past a buffer's end do nothing, where otherwise the driver
        // resets the GPU and the game with it. No cost could be measured on a Quadro
        // RTX 3000 or a UHD 630; Apple's GPUs are left as they are. YORK_ROBUST=0 or 1
        // decides it by hand.
#if defined(__APPLE__)
        constexpr bool kRobust = false;
#else
        constexpr bool kRobust = true;
#endif
        const char *robust = std::getenv("YORK_ROBUST");
        if (robust != nullptr ? robust[0] == '1' : kRobust)
            featureChain.get<vk::PhysicalDeviceFeatures2>().features.robustBufferAccess = vk::True;
        vk::PhysicalDeviceVulkan12Features vulkan12{};
        vulkan12.timelineSemaphore = capabilities_.timelineSemaphore;
        vulkan12.pNext = featureChain.get<vk::PhysicalDeviceVulkan13Features>().pNext;
        featureChain.get<vk::PhysicalDeviceVulkan13Features>().pNext = &vulkan12;
        auto extensions = requiredDeviceExtensions();
        // Costs nothing, and says which pass a GPU was in when the driver reset it.
        const bool checkpoints = std::ranges::any_of(physicalDevice_.enumerateDeviceExtensionProperties(), [](const auto &has) {
            return std::strcmp(has.extensionName, vk::NVDeviceDiagnosticCheckpointsExtensionName) == 0;
        });
        if (checkpoints)
            extensions.push_back(vk::NVDeviceDiagnosticCheckpointsExtensionName);
        gpu_markers::useCheckpoints(checkpoints);
        vk::DeviceCreateInfo deviceCreateInfo{
            .pNext = &featureChain.get<vk::PhysicalDeviceFeatures2>(),
            .queueCreateInfoCount = static_cast<uint32_t>(queueCreateInfos.size()),
            .pQueueCreateInfos = queueCreateInfos.data(),
            .enabledExtensionCount = static_cast<uint32_t>(extensions.size()),
            .ppEnabledExtensionNames = extensions.data()
        };

        device_ = vk::raii::Device(physicalDevice_, deviceCreateInfo);
        // YORK_TRACE_PIPELINES=1: a line before and after each pipeline is made,
        // to name the one a driver dies on.
        if (const char *trace = std::getenv("YORK_TRACE_PIPELINES"); trace != nullptr && trace[0] == '1')
            tracePipelines(device_);
        queue_ = vk::raii::Queue(device_, gQueueIndex, 0);
        transferQueue_ = vk::raii::Queue(device_, transferQueueIndex, 0);
    }

    void Device::queryCapabilities() {
        const auto chain = physicalDevice_.getProperties2<vk::PhysicalDeviceProperties2,
                                                          vk::PhysicalDeviceVulkan11Properties>();
        const auto &properties = chain.get<vk::PhysicalDeviceProperties2>().properties;
        const auto &v11 = chain.get<vk::PhysicalDeviceVulkan11Properties>();
        const bool computeSubgroups = static_cast<bool>(v11.subgroupSupportedStages & vk::ShaderStageFlagBits::eCompute);
        capabilities_.subgroupSize = computeSubgroups ? v11.subgroupSize : 0;
        capabilities_.subgroupArithmetic = computeSubgroups &&
            static_cast<bool>(v11.subgroupSupportedOperations & vk::SubgroupFeatureFlagBits::eArithmetic);
        capabilities_.subgroupBallot = computeSubgroups &&
            static_cast<bool>(v11.subgroupSupportedOperations & vk::SubgroupFeatureFlagBits::eBallot);
        capabilities_.subgroupShuffle = computeSubgroups &&
            static_cast<bool>(v11.subgroupSupportedOperations & vk::SubgroupFeatureFlagBits::eShuffle);
        capabilities_.timestampPeriodNs = properties.limits.timestampPeriod;
        capabilities_.maxComputeSharedMemory = properties.limits.maxComputeSharedMemorySize;
        capabilities_.maxComputeWorkGroupInvocations = properties.limits.maxComputeWorkGroupInvocations;
        const auto families = physicalDevice_.getQueueFamilyProperties();
        for (const auto &family : families)
            if ((family.queueFlags & vk::QueueFlagBits::eCompute) && family.timestampValidBits > 0)
                capabilities_.timestampsOnCompute = true;
        const auto features = physicalDevice_.getFeatures2<vk::PhysicalDeviceFeatures2,
                                                           vk::PhysicalDeviceVulkan12Features>();
        capabilities_.timelineSemaphore = features.get<vk::PhysicalDeviceVulkan12Features>().timelineSemaphore;
        capabilities_.storageImageExtendedFormats =
            features.get<vk::PhysicalDeviceFeatures2>().features.shaderStorageImageExtendedFormats;
        capabilities_.independentBlend = features.get<vk::PhysicalDeviceFeatures2>().features.independentBlend;
        capabilities_.drawIndirectFirstInstance =
            features.get<vk::PhysicalDeviceFeatures2>().features.drawIndirectFirstInstance;
        capabilities_.maxSamplerAnisotropy = features.get<vk::PhysicalDeviceFeatures2>().features.samplerAnisotropy
            ? physicalDevice_.getProperties().limits.maxSamplerAnisotropy
            : 1.0f;
        LOG_INFO("compute: subgroup {} (arith {}, ballot {}, shuffle {}), shared {} B, timeline {}",
                 capabilities_.subgroupSize, capabilities_.subgroupArithmetic, capabilities_.subgroupBallot,
                 capabilities_.subgroupShuffle, capabilities_.maxComputeSharedMemory, capabilities_.timelineSemaphore);
    }

    void Device::createTransientCommandPool() {
        const vk::CommandPoolCreateInfo poolCreateInfo{
            .flags = vk::CommandPoolCreateFlagBits::eTransient,
            .queueFamilyIndex = findTransferQueueFamilyIndex(),
        };

        transientTransferPool_ = device_.createCommandPool(poolCreateInfo);
    }

    void Device::initialize() {
        createInstance();

        // setup debug messaging only when the requested layer was found
        if (validationEnabled_) {
            constexpr vk::DebugUtilsMessageSeverityFlagsEXT severityFlags(
                vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning |
                vk::DebugUtilsMessageSeverityFlagBitsEXT::eError);
            constexpr vk::DebugUtilsMessageTypeFlagsEXT messageTypeFlags(
                vk::DebugUtilsMessageTypeFlagBitsEXT::eGeneral | vk::DebugUtilsMessageTypeFlagBitsEXT::ePerformance |
                vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation);
            vk::DebugUtilsMessengerCreateInfoEXT debugUtilsMessengerCreateInfoEXT;
            debugUtilsMessengerCreateInfoEXT.messageSeverity = severityFlags;
            debugUtilsMessengerCreateInfoEXT.messageType = messageTypeFlags;
            debugUtilsMessengerCreateInfoEXT.pfnUserCallback = &debugCallback;
            messenger_ = instance_.createDebugUtilsMessengerEXT(debugUtilsMessengerCreateInfoEXT);
        }

        pickPhysicalDevice();

        // setup surface (windowed only)
        if (window_ != nullptr) {
            VkSurfaceKHR rawSurface = VK_NULL_HANDLE;
            VkResult surfaceResult = VK_ERROR_INITIALIZATION_FAILED;
            // The surface attaches a Metal layer to the window's view, which
            // AppKit only allows from the thread that owns the window. A boot
            // thread hands it to the main thread.
            window_->runOnMainThread([&] {
                surfaceResult = glfwCreateWindowSurface(*instance_, window_->nativeHandle(), nullptr, &rawSurface);
            });
            if (surfaceResult != VK_SUCCESS)
                throw std::runtime_error("Failed to create the GLFW Vulkan surface.");
            surface_ = vk::raii::SurfaceKHR{instance_, rawSurface};
        }

        queryCapabilities();
        createLogicalDevice();
        createTransientCommandPool();
        // Only now is it safe for destructors to wait on the queue. A throw
        // above leaves the object partially built, and RAII members clean up.
        initialized_ = true;
    }
}
