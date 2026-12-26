#ifndef YORK_COMPUTE_CONTEXT_HXX
#define YORK_COMPUTE_CONTEXT_HXX

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <unordered_map>
#include <vector>

#include "render/device.hxx"
#include "render/vulkan_prelude.hxx"

// YorkCompute: the GPU compute foundation the fluid, soft-body and water
// simulations are built on. Storage buffers, compute kernels compiled from
// shaders/compute (or taken as SPIR-V from a packed game), descriptor sets
// allocated per frame slot, and a synchronous submit for setup, headless
// runs and tests. Works on a headless Device (no window, no swapchain).
//
// Portability rules every kernel follows (MoltenVK on Apple GPUs):
//   - no 64-bit atomics and no float atomics: accumulate in fixed point int32
//   - no forward-progress assumption between workgroups: multi-pass only
//   - shared memory under 32 KB per workgroup
namespace york::compute {
    using ShaderProvider = std::function<std::optional<std::vector<uint32_t>>(std::string_view)>;

    enum class Memory {
        Device,   // GPU only (device-local)
        Shared,   // mapped and GPU-visible: uploads, small per-frame data (device-local when the GPU has unified memory)
        Readback, // mapped for the CPU to read what the GPU wrote
    };

    class Buffer {
    public:
        Buffer() = default;
        Buffer(const render::Device &device, vk::DeviceSize bytes, Memory memory);
        Buffer(Buffer &&) noexcept = default;
        Buffer &operator=(Buffer &&) noexcept = default;
        Buffer(const Buffer &) = delete;
        Buffer &operator=(const Buffer &) = delete;
        ~Buffer();

        [[nodiscard]] vk::Buffer handle() const noexcept { return *buffer_; }
        [[nodiscard]] vk::DeviceSize size() const noexcept { return size_; }
        [[nodiscard]] bool valid() const noexcept { return size_ > 0; }
        // Null unless Shared or Readback.
        [[nodiscard]] void *mapped() const noexcept { return mapped_; }
        template <class T>
        [[nodiscard]] std::span<T> view() const {
            return {static_cast<T *>(mapped_), mapped_ ? static_cast<std::size_t>(size_ / sizeof(T)) : 0};
        }

    private:
        vk::raii::DeviceMemory memory_{nullptr};
        vk::raii::Buffer buffer_{nullptr};
        vk::DeviceSize size_{0};
        void *mapped_{nullptr};
    };

    // A buffer (or part of one) bound to a kernel binding.
    struct BufferRange {
        vk::Buffer buffer{};
        vk::DeviceSize offset{0};
        vk::DeviceSize range{vk::WholeSize};
        BufferRange(const Buffer &b) : buffer{b.handle()} {} // NOLINT: implicit on purpose
        explicit BufferRange(const vk::Buffer b) : buffer{b} {}
        BufferRange(const Buffer &b, const vk::DeviceSize offset_, const vk::DeviceSize range_)
            : buffer{b.handle()}, offset{offset_}, range{range_} {}
    };

    // A kernel's name and layout, as Context::kernel takes them.
    struct KernelSpec {
        std::string_view name;
        uint32_t bindings{0};
        uint32_t pushBytes{0};
    };

    struct Kernel {
        std::string name;
        uint32_t bindings{0};
        uint32_t pushBytes{0};
        vk::raii::DescriptorSetLayout setLayout{nullptr};
        vk::raii::PipelineLayout layout{nullptr};
        vk::raii::Pipeline pipeline{nullptr};
    };

    class Context {
    public:
        // Frame slots for descriptor sets: one per frame in flight, plus one
        // more so a slot is never reused while its frame may still run.
        static constexpr uint32_t kSlots = 3;
        // Workgroup size every engine kernel is written for.
        static constexpr uint32_t kGroupSize = 256;

        explicit Context(render::Device &device, ShaderProvider provider = {}, std::filesystem::path shaderDirectory = {});
        ~Context();
        Context(const Context &) = delete;
        Context &operator=(const Context &) = delete;

        [[nodiscard]] render::Device &device() noexcept { return device_; }
        [[nodiscard]] const render::Device &device() const noexcept { return device_; }
        [[nodiscard]] uint32_t queueFamily() const noexcept { return queueFamily_; }

        // The kernel `name` (e.g. "compute/scan_block.comp") with `bindings`
        // storage buffers at set 0, bindings 0..n-1, and `pushBytes` of push
        // constants. Built on first use, then cached.
        const Kernel &kernel(std::string_view name, uint32_t bindings, uint32_t pushBytes);

        // Builds `specs` on a background thread, so the frame that first
        // needs one does not stall on it: GLSL to SPIR-V to a Metal pipeline
        // is ~50 ms a kernel, and the liquid's first frame wants a dozen.
        // kernel() waits for one still being built rather than building it
        // again. Call from the thread that calls kernel().
        void prewarm(std::span<const KernelSpec> specs);

        // Starts recording a frame in `slot` (the renderer's frame index):
        // that slot's descriptor sets from its last use are freed. Only call
        // once the slot's previous frame has finished on the GPU.
        void beginFrame(uint32_t slot);

        // Binds `buffers` to the kernel's bindings in order, pushes `push`,
        // and dispatches `groups` workgroups (x, y, z).
        void dispatch(vk::CommandBuffer commands, const Kernel &kernel, std::initializer_list<BufferRange> buffers,
                      const void *push, uint32_t pushSize, uint32_t groupsX, uint32_t groupsY = 1, uint32_t groupsZ = 1);
        template <class Push>
        void dispatch(vk::CommandBuffer commands, const Kernel &kernel, std::initializer_list<BufferRange> buffers,
                      const Push &push, const uint32_t groupsX, const uint32_t groupsY = 1, const uint32_t groupsZ = 1) {
            dispatch(commands, kernel, buffers, &push, sizeof(Push), groupsX, groupsY, groupsZ);
        }
        // As dispatch, with the group counts read on the GPU from `args`
        // (a VkDispatchIndirectCommand: uint32 x, y, z). Whatever wrote them
        // must be made visible to the draw-indirect stage first.
        void dispatchIndirect(vk::CommandBuffer commands, const Kernel &kernel,
                              std::initializer_list<BufferRange> buffers, const void *push, uint32_t pushSize,
                              const BufferRange &args);
        // Workgroups covering `count` items at kGroupSize per group.
        [[nodiscard]] static uint32_t groupsFor(std::size_t count, uint32_t perGroup = kGroupSize) {
            return static_cast<uint32_t>((count + perGroup - 1) / perGroup);
        }

        // Compute writes visible to later compute reads and writes.
        void barrier(vk::CommandBuffer commands) const;
        // Any stage/access pair (compute to vertex input, transfer, host...).
        void barrier(vk::CommandBuffer commands, vk::PipelineStageFlags srcStage, vk::AccessFlags srcAccess,
                     vk::PipelineStageFlags dstStage, vk::AccessFlags dstAccess) const;
        // Fills `range` with `value` (a uint32), visible to compute after.
        void fill(vk::CommandBuffer commands, const BufferRange &range, uint32_t value) const;
        // Copies `bytes` from `source` to `target`, visible to compute and host after.
        void copy(vk::CommandBuffer commands, const BufferRange &source, const BufferRange &target, vk::DeviceSize bytes) const;
        // Plain (non-RAII) handles dispatch through the device's own table:
        // the engine never initializes Vulkan-Hpp's default dispatcher.
        [[nodiscard]] const vk::raii::detail::DeviceDispatcher &dispatcher() const {
            return *device_.getDevice().getDispatcher();
        }

        // Records with `record` and runs it to completion on the queue: for
        // setup, headless steps and tests. Uses its own descriptor sets, so
        // it does not disturb the frame slots.
        void submitAndWait(const std::function<void(vk::CommandBuffer)> &record);

    private:
        // Validates, allocates and writes a descriptor set, binds it with the
        // pipeline and pushes the constants.
        void bind(vk::CommandBuffer commands, const Kernel &kernel, std::initializer_list<BufferRange> buffers,
                  const void *push, uint32_t pushSize);
        [[nodiscard]] std::vector<uint32_t> loadSpirv(std::string_view name) const;
        // Creates the kernel's layouts and pipeline. Thread-safe.
        [[nodiscard]] std::unique_ptr<Kernel> build(std::string_view name, uint32_t bindings, uint32_t pushBytes) const;
        [[nodiscard]] vk::raii::DescriptorPool makePool() const;

        render::Device &device_;
        ShaderProvider provider_;
        std::filesystem::path shaderDirectory_;
        uint32_t queueFamily_{0};
        std::unordered_map<std::string, std::unique_ptr<Kernel>> kernels_;
        std::array<vk::raii::DescriptorPool, kSlots> pools_{nullptr, nullptr, nullptr};
        // More for a slot whose own ran out, kept for its later frames.
        std::array<std::vector<vk::raii::DescriptorPool>, kSlots> morePools_;
        uint32_t slot_{0};
        std::size_t moreUsed_{0};
        vk::raii::DescriptorPool immediatePool_{nullptr};
        vk::DescriptorPool active_{};
        vk::raii::CommandPool commandPool_{nullptr};
        // Kernels built by prewarm(): `warming_` names those not yet done,
        // `warmed_` holds those done until kernel() takes them.
        std::mutex warmMutex_;
        std::condition_variable warmDone_;
        std::unordered_set<std::string> warming_;
        std::unordered_map<std::string, std::unique_ptr<Kernel>> warmed_;
        std::atomic<bool> stopWarming_{false};
        std::thread warmThread_;
    };
}

#endif // YORK_COMPUTE_CONTEXT_HXX
