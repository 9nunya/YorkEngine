#ifndef YORK_GPU_RATING_HXX
#define YORK_GPU_RATING_HXX

#include <cstdint>
#include <string>

namespace york::render {
    class Device;
    class RenderPipeline;

    // How fast this machine's GPU is, measured rather than looked up by name:
    // the same chip runs at very different speeds in different laptops.
    struct GpuRating {
        // One 1280x720 pass of gpu_rating.frag in milliseconds (0: unknown).
        double passMs{0.0};
        // Its own memory in bytes, or for an integrated GPU the share it may use.
        std::uint64_t memory{0};
        bool integrated{false};
        // Draws in tiles and hides covered surfaces before shading (Apple).
        bool tiled{false};
        // Name and driver, to remember a rating by.
        std::string device;
    };

    // Reads the device's description only.
    [[nodiscard]] GpuRating describeGpu(const Device &device);
    // Runs the pass a few dozen times (60 to 150 ms, up to 1.5 s on a graphics card) and waits for it. Call
    // on the render thread between frames.
    [[nodiscard]] GpuRating rateGpu(const Device &device, const RenderPipeline &pipeline);
}
#endif //YORK_GPU_RATING_HXX
