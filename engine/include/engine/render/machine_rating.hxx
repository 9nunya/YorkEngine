#ifndef YORK_ENGINE_MACHINE_RATING_HXX
#define YORK_ENGINE_MACHINE_RATING_HXX

#include "render/gpu_rating.hxx"

namespace york::render {
    class VisualEngine;
}

namespace york::engine {
    // This machine's GPU rating: the remembered one if the GPU and its driver
    // are still the same, else measured now (render::rateGpu) and remembered.
    [[nodiscard]] render::GpuRating machineRating(const render::VisualEngine &visual);
}
#endif //YORK_ENGINE_MACHINE_RATING_HXX
