#include "compute/readback.hxx"

#include <stdexcept>

namespace york::compute {
    Readback::Readback(Context &context, const vk::DeviceSize capacity, const uint32_t slots)
        : context_{context}, capacity_{capacity} {
        if (capacity == 0 || slots == 0)
            throw std::invalid_argument("Readback needs a capacity and at least one slot");
        slots_.resize(slots);
        for (Slot &slot : slots_)
            slot.buffer = Buffer{context_.device(), capacity, Memory::Readback};
    }

    void Readback::record(const vk::CommandBuffer commands, const BufferRange &source, const vk::DeviceSize bytes,
                          const uint64_t frame) {
        if (bytes > capacity_)
            throw std::invalid_argument("Readback: more bytes than its capacity");
        Slot &slot = slots_[frame % slots_.size()];
        slot.frame = frame;
        slot.bytes = bytes;
        slot.pending = true;
        slot.ready = false;
        if (bytes > 0)
            context_.copy(commands, source, slot.buffer, bytes);
    }

    void Readback::retire(const uint64_t frame) {
        for (Slot &slot : slots_)
            if (slot.pending && slot.frame <= frame) {
                slot.pending = false;
                slot.ready = true;
            }
    }

    std::optional<Readback::Result> Readback::take() {
        Slot *newest = nullptr;
        for (Slot &slot : slots_)
            if (slot.ready && (newest == nullptr || slot.frame > newest->frame))
                newest = &slot;
        if (newest == nullptr)
            return std::nullopt;
        for (Slot &slot : slots_)
            slot.ready = false;
        return Result{newest->frame, {static_cast<const std::byte *>(newest->buffer.mapped()),
                                      static_cast<std::size_t>(newest->bytes)}};
    }

    Profiler::Profiler(Context &context, const uint32_t maxMarks, const uint32_t slots)
        : context_{context}, maxMarks_{maxMarks},
          supported_{context.device().capabilities().timestampsOnCompute &&
                     context.device().capabilities().timestampPeriodNs > 0.0f} {
        labels_.resize(slots);
        if (supported_)
            pool_ = context_.device().getDevice().createQueryPool(vk::QueryPoolCreateInfo{
                .queryType = vk::QueryType::eTimestamp, .queryCount = maxMarks * slots,
            });
    }

    void Profiler::begin(const vk::CommandBuffer commands, const uint32_t slot) {
        current_ = slot % static_cast<uint32_t>(labels_.size());
        labels_[current_].clear();
        if (!supported_)
            return;
        commands.resetQueryPool(*pool_, current_ * maxMarks_, maxMarks_, context_.dispatcher());
        labels_[current_].emplace_back();
        commands.writeTimestamp(vk::PipelineStageFlagBits::eTopOfPipe, *pool_, current_ * maxMarks_,
                                context_.dispatcher());
    }

    void Profiler::mark(const vk::CommandBuffer commands, const std::string_view label) {
        std::vector<std::string> &labels = labels_[current_];
        if (!supported_ || labels.empty() || labels.size() >= maxMarks_)
            return;
        const auto index = static_cast<uint32_t>(labels.size());
        labels.emplace_back(label);
        commands.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *pool_, current_ * maxMarks_ + index,
                                context_.dispatcher());
    }

    std::vector<std::pair<std::string, double>> Profiler::resolve(const uint32_t slot) {
        std::vector<std::pair<std::string, double>> result;
        const uint32_t s = slot % static_cast<uint32_t>(labels_.size());
        const std::vector<std::string> &labels = labels_[s];
        if (!supported_ || labels.size() < 2)
            return result;
        const auto count = static_cast<uint32_t>(labels.size());
        const auto [status, stamps] = pool_.getResults<uint64_t>(
            s * maxMarks_, count, count * sizeof(uint64_t), sizeof(uint64_t), vk::QueryResultFlagBits::e64);
        if (status != vk::Result::eSuccess)
            return result;
        const double period = context_.device().capabilities().timestampPeriodNs * 1.0e-6;
        for (uint32_t i = 1; i < count; ++i)
            result.emplace_back(labels[i], static_cast<double>(stamps[i] - stamps[i - 1]) * period);
        return result;
    }
}
