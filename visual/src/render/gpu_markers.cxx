#include "render/gpu_markers.hxx"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

namespace york::render::gpu_markers {
    namespace {
        constexpr uint32_t kMarksPerSlot = 64;

        struct Slot {
            std::array<const char *, kMarksPerSlot> labels{};
            uint32_t count{0};
            bool written{false};
        };

        // Running per-label totals between reports, in first-seen order so
        // the printout follows the frame.
        struct Total {
            const char *label;
            double ms;
        };

        struct State {
            vk::raii::QueryPool pool{nullptr};
            double periodNs{0.0};
            std::vector<Slot> slots;
            uint32_t current{0};
            bool recording{false};
            bool checkpoints{false};
            std::vector<Total> totals;
            uint64_t frames{0};
            std::vector<double> frameMs;
            std::chrono::steady_clock::time_point lastReport{std::chrono::steady_clock::now()};
        };

        State &state() {
            static State s;
            return s;
        }

        void report() {
            State &s = state();
            const auto now = std::chrono::steady_clock::now();
            if (now - s.lastReport < std::chrono::seconds{1} || s.frames == 0)
                return;
            const double n = static_cast<double>(s.frames);
            std::sort(s.frameMs.begin(), s.frameMs.end());
            const auto pct = [&](const double p) {
                return s.frameMs[std::min(s.frameMs.size() - 1, static_cast<std::size_t>(p * s.frameMs.size()))];
            };
            double sum = 0.0;
            for (const Total &t : s.totals)
                sum += t.ms;
            std::fprintf(stderr, "[gpu] %.2f ms/frame (p50 %.2f p95 %.2f p99 %.2f) |", sum / n, pct(0.50), pct(0.95),
                         pct(0.99));
            for (const Total &t : s.totals)
                std::fprintf(stderr, " %s %.2f", t.label, t.ms / n);
            std::fprintf(stderr, "\n");
            s.totals.clear();
            s.frameMs.clear();
            s.frames = 0;
            s.lastReport = now;
        }
    }

    bool enabled() {
        return state().recording;
    }

    void useCheckpoints(const bool on) {
        state().checkpoints = on;
    }

    std::string lastPasses(const vk::raii::Queue &queue) {
        std::string text;
        if (!state().checkpoints)
            return text;
        for (const vk::CheckpointDataNV &point : queue.getCheckpointDataNV())
            if (point.pCheckpointMarker != nullptr)
                text += std::string{text.empty() ? "" : ", "} + (point.stage == vk::PipelineStageFlagBits::eTopOfPipe
                    ? "began what follows '" : "finished '") + static_cast<const char *>(point.pCheckpointMarker) + "'";
        return text;
    }

    void create(const vk::raii::Device &device, const float timestampPeriodNs, const uint32_t slots) {
        State &s = state();
        vk::QueryPoolCreateInfo info;
        info.queryType = vk::QueryType::eTimestamp;
        info.queryCount = kMarksPerSlot * slots;
        s.pool = vk::raii::QueryPool{device, info};
        s.periodNs = timestampPeriodNs;
        s.slots.assign(slots, Slot{});
    }

    void destroy() {
        State &s = state();
        s.pool = nullptr;
        s.slots.clear();
        s.recording = false;
    }

    void beginSlot(const vk::raii::CommandBuffer &commandBuffer, const uint32_t slot) {
        State &s = state();
        if (!*s.pool || slot >= s.slots.size())
            return;
        commandBuffer.resetQueryPool(*s.pool, slot * kMarksPerSlot, kMarksPerSlot);
        s.current = slot;
        s.slots[slot].count = 0;
        s.slots[slot].written = true;
        s.recording = true;
        mark(commandBuffer, nullptr);   // the frame's origin
    }

    void mark(const vk::raii::CommandBuffer &commandBuffer, const char *label) {
        State &s = state();
        if (s.checkpoints && label != nullptr)
            commandBuffer.setCheckpointNV(label);
        if (!s.recording)
            return;
        Slot &slot = s.slots[s.current];
        if (slot.count >= kMarksPerSlot)
            return;
        commandBuffer.writeTimestamp(slot.count == 0 ? vk::PipelineStageFlagBits::eTopOfPipe
                                                     : vk::PipelineStageFlagBits::eBottomOfPipe,
                                     *s.pool, s.current * kMarksPerSlot + slot.count);
        slot.labels[slot.count++] = label;
    }

    void collect(const uint32_t slotIndex) {
        State &s = state();
        if (!*s.pool || slotIndex >= s.slots.size())
            return;
        Slot &slot = s.slots[slotIndex];
        if (!slot.written || slot.count < 2)
            return;
        const auto [result, stamps] = s.pool.getResults<uint64_t>(
            slotIndex * kMarksPerSlot, slot.count, slot.count * sizeof(uint64_t), sizeof(uint64_t),
            vk::QueryResultFlagBits::e64);
        slot.written = false;
        if (result != vk::Result::eSuccess)
            return;   // not ready (the slot's first frames)
        const double toMs = s.periodNs * 1.0e-6;
        double frame = 0.0;
        for (uint32_t i = 1; i < slot.count; ++i) {
            const double ms = stamps[i] >= stamps[i - 1] ? static_cast<double>(stamps[i] - stamps[i - 1]) * toMs : 0.0;
            frame += ms;
            const char *label = slot.labels[i];
            auto it = std::ranges::find_if(s.totals, [&](const Total &t) {
                return t.label == label || std::strcmp(t.label, label) == 0;
            });
            if (it == s.totals.end())
                s.totals.push_back({label, ms});
            else
                it->ms += ms;
        }
        s.frameMs.push_back(frame);
        ++s.frames;
        report();
    }
}
