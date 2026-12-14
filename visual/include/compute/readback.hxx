#ifndef YORK_COMPUTE_READBACK_HXX
#define YORK_COMPUTE_READBACK_HXX

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "compute/context.hxx"

namespace york::compute {
    // Results the GPU produced, brought back to the CPU without ever waiting
    // for it: each frame copies into its own slot, and the slot is read once
    // the owner says that frame has finished (retire). Gameplay sees them
    // one to two frames late, by design.
    class Readback {
    public:
        Readback(Context &context, vk::DeviceSize capacity, uint32_t slots = Context::kSlots);

        // Copies `bytes` of `source` into the slot of `frame`.
        void record(vk::CommandBuffer commands, const BufferRange &source, vk::DeviceSize bytes, uint64_t frame);
        // Every submission up to and including `frame` has finished.
        void retire(uint64_t frame);

        struct Result {
            uint64_t frame;
            std::span<const std::byte> bytes;
        };
        // The newest finished copy not taken yet (older finished ones are
        // dropped); valid until the next record() into that slot.
        [[nodiscard]] std::optional<Result> take();
        [[nodiscard]] vk::DeviceSize capacity() const noexcept { return capacity_; }

    private:
        struct Slot {
            Buffer buffer;
            uint64_t frame{0};
            vk::DeviceSize bytes{0};
            bool pending{false};
            bool ready{false};
        };
        Context &context_;
        vk::DeviceSize capacity_;
        std::vector<Slot> slots_;
    };

    // GPU time between labelled points of a frame's compute work, per pass.
    class Profiler {
    public:
        Profiler(Context &context, uint32_t maxMarks = 64, uint32_t slots = Context::kSlots);

        // Starts `slot`'s timings (its previous frame must have finished).
        void begin(vk::CommandBuffer commands, uint32_t slot);
        // A timestamp once the work recorded so far is done; the time since
        // the previous mark is reported under `label`.
        void mark(vk::CommandBuffer commands, std::string_view label);
        // Milliseconds per label for `slot`, once its frame has finished.
        [[nodiscard]] std::vector<std::pair<std::string, double>> resolve(uint32_t slot);
        [[nodiscard]] bool supported() const noexcept { return supported_; }

    private:
        Context &context_;
        uint32_t maxMarks_;
        bool supported_;
        vk::raii::QueryPool pool_{nullptr};
        std::vector<std::vector<std::string>> labels_;
        uint32_t current_{0};
    };
}

#endif // YORK_COMPUTE_READBACK_HXX
