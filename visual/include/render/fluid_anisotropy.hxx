#ifndef YORK_FLUID_ANISOTROPY_HXX
#define YORK_FLUID_ANISOTROPY_HXX

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include <glm/glm.hpp>

#include "compute/context.hxx"
#include "compute/primitives.hxx"

namespace york::render {
    // A liquid drop's drawn shape (shaders/compute/fluid_anisotropy.comp):
    // an ellipsoid round a smoothed centre, its three orthogonal axes with
    // their semi-axis lengths. Every particle pass of the fluid renderer
    // ray-casts these instead of spheres.
    struct alignas(16) FluidEllipsoid {
        glm::vec4 centreRadius{};          // smoothed world centre (m), the drop's own radius (m)
        std::array<glm::vec4, 3> axes{};   // unit direction, w semi-axis length (m); longest first
    };
    static_assert(sizeof(FluidEllipsoid) == 64);

    // The anisotropy pre-pass of the fluid renderer (Yu & Turk 2013): from
    // the frame's particles (FluidParticle, as uploaded or as a GPU solver
    // wrote them) the ellipsoid each drop is drawn as. Streams become thin
    // filaments, sheets flatten, a drop on its own stays a sphere unless it
    // moves fast, when it is swept along its motion for the shutter time.
    // All on the GPU: positions packed, hashed (compute::SpatialHash), then
    // one kernel per liquid.
    class FluidAnisotropy {
    public:
        // One liquid: its drops are particles [first, first + count), and
        // only its own drops are its neighbours. With `run` set the range is
        // read on the GPU instead, from entry `run` of the draws buffer
        // record() is given (a GPU solver's VkDrawIndirectCommand per liquid,
        // {6, count, 0, first}), so it is this frame's however the solver
        // compacted.
        static constexpr uint32_t kNoRun = 0xFFFFFFFFu;
        struct Liquid {
            uint32_t first{0};
            uint32_t count{0};
            float radius{0.0f};     // its drops' typical drawn radius (m): sizes the search
            float shutter{0.0f};    // s of motion a lone drop is swept along
            float maxStretch{12.0f}; // longest semi-axis, in drop radii
            uint32_t run{kNoRun};
            float radiusScale{1.0f}; // drawn radius over a particle's own (FluidParticle::positionRadius.w)
        };
        // Neighbour radius in drop radii, k_r and lambda (Yu & Turk).
        static constexpr float kSupportRadii = 2.5f;
        static constexpr float kMaxRatio = 4.0f;
        static constexpr float kSmoothing = 0.9f;

        explicit FluidAnisotropy(compute::Context &context);
        // The kernels it dispatches, its hash's included (Context::prewarm).
        [[nodiscard]] static std::vector<compute::KernelSpec> kernels();

        // Records the pass: `particles` holds `total` FluidParticles,
        // `ellipsoids` receives as many FluidEllipsoids. Ends with the
        // ellipsoids visible to vertex and fragment shaders. Its buffers are
        // reused every call: only record again once the GPU is done with the
        // last recording (one instance per frame slot). `runs`: the draws
        // buffer liquids with a `run` read their range from (needed only then).
        void record(vk::CommandBuffer commands, const compute::BufferRange &particles,
                    const compute::BufferRange &ellipsoids, std::size_t total, std::span<const Liquid> liquids,
                    const compute::BufferRange *runs = nullptr);

    private:
        compute::Context &context_;
        std::size_t capacity_{0};
        compute::Buffer points_;
        std::unique_ptr<compute::SpatialHash> hash_;
    };
}

#endif // YORK_FLUID_ANISOTROPY_HXX
