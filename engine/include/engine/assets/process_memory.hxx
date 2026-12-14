#ifndef YORK_ENGINE_ASSETS_PROCESS_MEMORY_HXX
#define YORK_ENGINE_ASSETS_PROCESS_MEMORY_HXX

#include <cstdint>

namespace york::engine {
    // Bytes of physical memory this process holds right now (0 where the platform cannot say).
    // On Apple silicon the GPU shares this memory, so it includes GPU resources.
    [[nodiscard]] std::uint64_t processResidentBytes();
}

#endif // YORK_ENGINE_ASSETS_PROCESS_MEMORY_HXX
