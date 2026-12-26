#include "compute/context.hxx"

#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <utility>

#include "render/shader.hxx"
#include "util/fs.hxx"

namespace york::compute {
    namespace {
        constexpr vk::BufferUsageFlags kUsage = vk::BufferUsageFlagBits::eStorageBuffer |
                                                vk::BufferUsageFlagBits::eTransferSrc |
                                                vk::BufferUsageFlagBits::eTransferDst |
                                                vk::BufferUsageFlagBits::eVertexBuffer |
                                                vk::BufferUsageFlagBits::eIndexBuffer |
                                                vk::BufferUsageFlagBits::eIndirectBuffer;

        // The first memory type allowed by `bits` that has every flag of one
        // of `choices`, tried in order.
        uint32_t chooseMemory(const render::Device &device, const uint32_t bits,
                              std::initializer_list<vk::MemoryPropertyFlags> choices) {
            const auto properties = device.getPhysicalDevice().getMemoryProperties();
            for (const vk::MemoryPropertyFlags wanted : choices)
                for (uint32_t i = 0; i < properties.memoryTypeCount; ++i)
                    if ((bits & (1u << i)) != 0 && (properties.memoryTypes[i].propertyFlags & wanted) == wanted)
                        return i;
            throw std::runtime_error("no Vulkan memory type for a compute buffer");
        }
    }

    Buffer::Buffer(const render::Device &device, const vk::DeviceSize bytes, const Memory memory) {
        if (bytes == 0)
            throw std::invalid_argument("a compute buffer needs a size");
        buffer_ = device.getDevice().createBuffer(vk::BufferCreateInfo{
            .size = bytes, .usage = kUsage, .sharingMode = vk::SharingMode::eExclusive,
        });
        const vk::MemoryRequirements requirements = buffer_.getMemoryRequirements();
        using F = vk::MemoryPropertyFlagBits;
        const vk::MemoryPropertyFlags visible = F::eHostVisible | F::eHostCoherent;
        uint32_t type = 0;
        switch (memory) {
            case Memory::Device:
                type = chooseMemory(device, requirements.memoryTypeBits, {F::eDeviceLocal, {}});
                break;
            case Memory::Shared:
                // Unified memory (Apple GPUs): mapped and as fast as device memory.
                type = chooseMemory(device, requirements.memoryTypeBits, {visible | F::eDeviceLocal, visible});
                break;
            case Memory::Readback:
                type = chooseMemory(device, requirements.memoryTypeBits, {visible | F::eHostCached, visible});
                break;
        }
        memory_ = device.getDevice().allocateMemory(vk::MemoryAllocateInfo{
            .allocationSize = requirements.size, .memoryTypeIndex = type,
        });
        buffer_.bindMemory(*memory_, 0);
        size_ = bytes;
        if (memory != Memory::Device)
            mapped_ = memory_.mapMemory(0, bytes);
    }

    Buffer::~Buffer() {
        if (mapped_ != nullptr && *memory_)
            memory_.unmapMemory();
    }

    Context::Context(render::Device &device, ShaderProvider provider, std::filesystem::path shaderDirectory)
        : device_{device}, provider_{std::move(provider)}, shaderDirectory_{std::move(shaderDirectory)} {
        if (shaderDirectory_.empty()) {
#if defined(YORK_SOURCE_ROOT)
            shaderDirectory_ = std::filesystem::path{YORK_SOURCE_ROOT} / "shaders";
#else
            shaderDirectory_ = std::filesystem::current_path() / "shaders";
#endif
        }
        queueFamily_ = device_.findGraphicsQueueFamilyIndex();
        if (queueFamily_ == ~0u)
            throw std::runtime_error("no graphics+compute queue for YorkCompute");
        for (auto &pool : pools_)
            pool = makePool();
        immediatePool_ = makePool();
        active_ = *pools_[0];
        commandPool_ = device_.getDevice().createCommandPool(vk::CommandPoolCreateInfo{
            .flags = vk::CommandPoolCreateFlagBits::eTransient | vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
            .queueFamilyIndex = queueFamily_,
        });
    }

    Context::~Context() {
        stopWarming_ = true;
        if (warmThread_.joinable())
            warmThread_.join();
    }

    void Context::prewarm(const std::span<const KernelSpec> specs) {
        if (warmThread_.joinable())
            warmThread_.join();
        struct Job {
            std::string name;
            uint32_t bindings;
            uint32_t pushBytes;
        };
        std::vector<Job> jobs;
        {
            const std::lock_guard lock{warmMutex_};
            for (const KernelSpec &spec : specs) {
                std::string name{spec.name};
                if (kernels_.contains(name) || warmed_.contains(name) || !warming_.insert(name).second)
                    continue;
                jobs.push_back({std::move(name), spec.bindings, spec.pushBytes});
            }
        }
        if (jobs.empty())
            return;
        warmThread_ = std::thread{[this, jobs = std::move(jobs)] {
            for (const Job &job : jobs) {
                std::unique_ptr<Kernel> built;
                if (!stopWarming_) {
                    try {
                        built = build(job.name, job.bindings, job.pushBytes);
                    } catch (const std::exception &error) {
                        // kernel() builds it again on first use and reports the error there.
                        std::cerr << "[compute] could not prebuild " << job.name << ": " << error.what() << '\n';
                    }
                }
                const std::lock_guard lock{warmMutex_};
                warming_.erase(job.name);
                if (built)
                    warmed_.emplace(job.name, std::move(built));
                warmDone_.notify_all();
            }
        }};
    }

    vk::raii::DescriptorPool Context::makePool() const {
        // Sized for a frame of every simulation: a few hundred dispatches of
        // up to eight buffers each.
        const vk::DescriptorPoolSize size{.type = vk::DescriptorType::eStorageBuffer, .descriptorCount = 8192};
        return device_.getDevice().createDescriptorPool(vk::DescriptorPoolCreateInfo{
            .maxSets = 1024, .poolSizeCount = 1, .pPoolSizes = &size,
        });
    }

    std::vector<uint32_t> Context::loadSpirv(const std::string_view name) const {
        // A packed game ships SPIR-V; development builds compile the GLSL.
        if (provider_) {
            if (auto words = provider_(name))
                return std::move(*words);
            throw std::runtime_error("compute kernel missing from game data: " + std::string{name});
        }
        const std::filesystem::path file = shaderDirectory_ / std::string{name};
        const std::string source = render::expandIncludes(util::fs::read_file_string(file), shaderDirectory_);
        const render::ShaderCompiler compiler;
        auto words = compiler.compile(source, render::ShaderStage::Compute, name);
        if (words.empty())
            throw std::runtime_error("could not compile compute kernel " + std::string{name});
        return words;
    }

    std::unique_ptr<Kernel> Context::build(const std::string_view name, const uint32_t bindings,
                                           const uint32_t pushBytes) const {
        if (pushBytes % 4 != 0 || pushBytes > 128)
            throw std::invalid_argument("compute push constants must be a multiple of 4 and at most 128 bytes");
        auto kernel = std::make_unique<Kernel>();
        kernel->name = std::string{name};
        kernel->bindings = bindings;
        kernel->pushBytes = pushBytes;

        std::vector<vk::DescriptorSetLayoutBinding> layoutBindings(bindings);
        for (uint32_t i = 0; i < bindings; ++i)
            layoutBindings[i] = vk::DescriptorSetLayoutBinding{
                .binding = i, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eCompute,
            };
        kernel->setLayout = device_.getDevice().createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo{
            .bindingCount = bindings, .pBindings = layoutBindings.data(),
        });
        const vk::DescriptorSetLayout setLayout = *kernel->setLayout;
        const vk::PushConstantRange push{.stageFlags = vk::ShaderStageFlagBits::eCompute, .offset = 0, .size = pushBytes};
        kernel->layout = device_.getDevice().createPipelineLayout(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1, .pSetLayouts = &setLayout,
            .pushConstantRangeCount = pushBytes > 0 ? 1u : 0u, .pPushConstantRanges = pushBytes > 0 ? &push : nullptr,
        });

        const std::vector<uint32_t> words = loadSpirv(name);
        const vk::raii::ShaderModule module = device_.getDevice().createShaderModule(vk::ShaderModuleCreateInfo{
            .codeSize = words.size() * sizeof(uint32_t), .pCode = words.data(),
        });
        const vk::ComputePipelineCreateInfo create{
            .stage = vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eCompute, .module = *module, .pName = "main",
            },
            .layout = *kernel->layout,
        };
        static const bool trace = std::getenv("YORK_TRACE_PIPELINES") != nullptr;
        if (trace)
            std::cerr << "[pipeline] kernel " << kernel->name << std::endl;
        kernel->pipeline = device_.getDevice().createComputePipeline(nullptr, create);
        return kernel;
    }

    const Kernel &Context::kernel(const std::string_view name, const uint32_t bindings, const uint32_t pushBytes) {
        const std::string key{name};
        auto found = kernels_.find(key);
        if (found == kernels_.end()) {
            std::unique_ptr<Kernel> built;
            {
                // Prebuilt (prewarm), or being built: wait for it.
                std::unique_lock lock{warmMutex_};
                warmDone_.wait(lock, [&] { return !warming_.contains(key); });
                if (const auto warm = warmed_.find(key); warm != warmed_.end()) {
                    built = std::move(warm->second);
                    warmed_.erase(warm);
                }
            }
            if (!built)
                built = build(name, bindings, pushBytes);
            found = kernels_.emplace(key, std::move(built)).first;
        }
        if (found->second->bindings != bindings || found->second->pushBytes != pushBytes)
            throw std::logic_error("compute kernel " + key + " requested with a different layout");
        return *found->second;
    }

    void Context::beginFrame(const uint32_t slot) {
        vk::raii::DescriptorPool &pool = pools_[slot % kSlots];
        pool.reset();
        active_ = *pool;
        slot_ = slot % kSlots;
        for (vk::raii::DescriptorPool &more : morePools_[slot_])
            more.reset();
        moreUsed_ = 0;
    }

    void Context::dispatch(const vk::CommandBuffer commands, const Kernel &kernel,
                           const std::initializer_list<BufferRange> buffers, const void *push, const uint32_t pushSize,
                           const uint32_t groupsX, const uint32_t groupsY, const uint32_t groupsZ) {
        if (buffers.size() != kernel.bindings)
            throw std::logic_error("compute kernel " + kernel.name + " bound with the wrong number of buffers");
        if (pushSize != kernel.pushBytes)
            throw std::logic_error("compute kernel " + kernel.name + " pushed the wrong number of bytes");
        if (groupsX == 0 || groupsY == 0 || groupsZ == 0)
            return;
        bind(commands, kernel, buffers, push, pushSize);
        commands.dispatch(groupsX, groupsY, groupsZ, dispatcher());
    }

    void Context::dispatchIndirect(const vk::CommandBuffer commands, const Kernel &kernel,
                                   const std::initializer_list<BufferRange> buffers, const void *push,
                                   const uint32_t pushSize, const BufferRange &args) {
        bind(commands, kernel, buffers, push, pushSize);
        commands.dispatchIndirect(args.buffer, args.offset, dispatcher());
    }

    void Context::bind(const vk::CommandBuffer commands, const Kernel &kernel,
                       const std::initializer_list<BufferRange> buffers, const void *push, const uint32_t pushSize) {
        if (buffers.size() != kernel.bindings)
            throw std::logic_error("compute kernel " + kernel.name + " bound with the wrong number of buffers");
        if (pushSize != kernel.pushBytes)
            throw std::logic_error("compute kernel " + kernel.name + " pushed the wrong number of bytes");
        const vk::DescriptorSetLayout setLayout = *kernel.setLayout;
        const vk::Device device = *device_.getDevice();
        const auto &d = dispatcher();
        vk::DescriptorSet set{};
        vk::DescriptorSetAllocateInfo allocate{.descriptorPool = active_, .descriptorSetCount = 1, .pSetLayouts = &setLayout};
        vk::Result allocated = device.allocateDescriptorSets(&allocate, &set, d);
        if (allocated == vk::Result::eErrorOutOfPoolMemory || allocated == vk::Result::eErrorFragmentedPool) {
            auto &more = morePools_[slot_];
            if (moreUsed_ == more.size())
                more.push_back(makePool());
            active_ = *more[moreUsed_++];
            allocate.descriptorPool = active_;
            allocated = device.allocateDescriptorSets(&allocate, &set, d);
        }
        if (allocated != vk::Result::eSuccess)
            throw std::runtime_error("YorkCompute ran out of descriptor sets this frame");

        std::array<vk::DescriptorBufferInfo, 16> infos{};
        std::array<vk::WriteDescriptorSet, 16> writes{};
        if (buffers.size() > infos.size())
            throw std::logic_error("a compute kernel binds at most 16 buffers");
        uint32_t i = 0;
        for (const BufferRange &range : buffers) {
            infos[i] = vk::DescriptorBufferInfo{.buffer = range.buffer, .offset = range.offset, .range = range.range};
            writes[i] = vk::WriteDescriptorSet{
                .dstSet = set, .dstBinding = i, .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &infos[i],
            };
            ++i;
        }
        device.updateDescriptorSets(i, writes.data(), 0, nullptr, d);
        commands.bindPipeline(vk::PipelineBindPoint::eCompute, *kernel.pipeline, d);
        commands.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *kernel.layout, 0, 1, &set, 0, nullptr, d);
        if (pushSize > 0)
            commands.pushConstants(*kernel.layout, vk::ShaderStageFlagBits::eCompute, 0, pushSize, push, d);
    }

    void Context::barrier(const vk::CommandBuffer commands) const {
        barrier(commands, vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderWrite,
                vk::PipelineStageFlagBits::eComputeShader,
                vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite);
    }

    void Context::barrier(const vk::CommandBuffer commands, const vk::PipelineStageFlags srcStage,
                          const vk::AccessFlags srcAccess, const vk::PipelineStageFlags dstStage,
                          const vk::AccessFlags dstAccess) const {
        const vk::MemoryBarrier memory{.srcAccessMask = srcAccess, .dstAccessMask = dstAccess};
        commands.pipelineBarrier(srcStage, dstStage, {}, 1, &memory, 0, nullptr, 0, nullptr, dispatcher());
    }

    void Context::fill(const vk::CommandBuffer commands, const BufferRange &range, const uint32_t value) const {
        commands.fillBuffer(range.buffer, range.offset, range.range, value, dispatcher());
        barrier(commands, vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite,
                vk::PipelineStageFlagBits::eComputeShader,
                vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite);
    }

    void Context::copy(const vk::CommandBuffer commands, const BufferRange &source, const BufferRange &target,
                       const vk::DeviceSize bytes) const {
        barrier(commands, vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderWrite,
                vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferRead);
        const vk::BufferCopy region{.srcOffset = source.offset, .dstOffset = target.offset, .size = bytes};
        commands.copyBuffer(source.buffer, target.buffer, 1, &region, dispatcher());
        barrier(commands, vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite,
                vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eHost,
                vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eHostRead);
    }

    void Context::submitAndWait(const std::function<void(vk::CommandBuffer)> &record) {
        const vk::DescriptorPool previous = active_;
        immediatePool_.reset();
        active_ = *immediatePool_;
        vk::raii::CommandBuffers buffers{device_.getDevice(), vk::CommandBufferAllocateInfo{
            .commandPool = *commandPool_, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1,
        }};
        vk::raii::CommandBuffer &commands = buffers.front();
        commands.begin(vk::CommandBufferBeginInfo{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        try {
            record(*commands);
        } catch (...) {
            active_ = previous;
            throw;
        }
        commands.end();
        const vk::raii::Fence fence = device_.getDevice().createFence({});
        const vk::CommandBuffer handle = *commands;
        const vk::SubmitInfo submit{.commandBufferCount = 1, .pCommandBuffers = &handle};
        device_.getQueue().submit(submit, *fence);
        const vk::Result waited = device_.getDevice().waitForFences(*fence, vk::True, UINT64_MAX);
        active_ = previous;
        if (waited != vk::Result::eSuccess)
            throw std::runtime_error("YorkCompute submission did not finish");
    }
}
