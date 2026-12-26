#ifndef YORK_RENDER_GPU_MARKERS_HXX
#define YORK_RENDER_GPU_MARKERS_HXX

#include <cstdint>
#include <string>

#include <vulkan/vulkan_raii.hpp>

// Fine-grained GPU pass timing (opt-in, YORK_FRAME_TIMING=1).
//
// Any pass recorder can drop a named timestamp into the frame's command
// buffer with `gpu_markers::mark(cmd, "label")`; the time between a mark and
// the one before it is charged to that label. The renderer owns the query
// pool: it opens a frame slot before recording and reads the slot back after
// the slot's fence has signalled, so the readback never stalls the GPU.
// Averages print to stderr once a second, next to the coarse stage profile.
//
// Marks must sit outside dynamic-rendering scopes: tile GPUs (MoltenVK on
// Apple silicon) only resolve timestamps at encoder boundaries, so a mark in
// the middle of a render pass would be charged to the wrong label.
namespace york::render::gpu_markers {
    // Whether marks are being recorded at all (cheap; checked by `mark`).
    [[nodiscard]] bool enabled();

    // `label` must have static storage duration: it is kept by pointer.
    void mark(const vk::raii::CommandBuffer &commandBuffer, const char *label);

    // On NVIDIA cards every mark also leaves a checkpoint, timing or not: when the
    // driver resets the GPU they say how far it had got. `lastPasses` reads them.
    void useCheckpoints(bool on);
    [[nodiscard]] std::string lastPasses(const vk::raii::Queue &queue);

    // Renderer side.
    void create(const vk::raii::Device &device, float timestampPeriodNs, uint32_t slots);
    void destroy();
    void beginSlot(const vk::raii::CommandBuffer &commandBuffer, uint32_t slot);
    void collect(uint32_t slot);
}

#endif //YORK_RENDER_GPU_MARKERS_HXX
