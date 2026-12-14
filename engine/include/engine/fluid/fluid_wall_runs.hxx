#ifndef YORK_ENGINE_FLUID_WALL_RUNS_HXX
#define YORK_ENGINE_FLUID_WALL_RUNS_HXX

#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#include <glm/glm.hpp>

// Liquid on walls (fixed surfaces facing sideways, which the GPU surface
// layer, a height field, cannot hold): a film where a drop struck, and what
// the wall cannot hold running down it as a streak until it meets the floor,
// where it drains into the surface layer's pool (step()'s drains). Runs dry
// like the liquid (blood leaves a dark streak, water evaporates away). Their
// outlines are not stored: the renderer grows them from the seed as decals.
//
// Pure data and arithmetic, no rendering or world: unit-testable alone.
namespace york::engine::fluid {
    struct WallRunSettings {
        float filmThickness{0.0012f}; // m: the film a wall holds (blood ~1.2 mm, water ~0.8)
        float spreadTime{1.2f};       // s: how quickly a landing spreads to its full area
        float dryTime{90.0f};         // s until dry (0: never)
        float residue{1.0f};          // 0..1 of the film left once dry (blood 1, water 0)
        float runSpeed{0.25f};        // m/s a full run creeps down a wall
        float splashSpeed{2.5f};      // m/s into a surface past which a landing splatters
        std::uint32_t maxRuns{512};
    };

    struct WallRun {
        glm::vec3 position{0.0f};
        glm::vec3 normal{1.0f, 0.0f, 0.0f};
        // In the surface: the way the landing was going (a splat stretches
        // this way), or straight down the wall.
        glm::vec3 along{0.0f, -1.0f, 0.0f};
        float volume{0.0f};     // m^3 of liquid on the wall here (the landing and its run)
        float radius{0.0f};     // m across, now (grows toward its volume's area)
        float elongation{1.0f}; // >= 1: length over width
        float splash{0.0f};     // 0..1: how hard it landed
        float age{0.0f};        // s since its last fresh liquid
        float runLength{0.0f};  // m it has run down the wall
        // m below `position` the floor is (infinity: none found): the run
        // stops there and the rest drains onto it.
        float drop{std::numeric_limits<float>::infinity()};
        std::uint32_t seed{0};
        std::uint64_t body{0};  // the wall's body (0: terrain or unknown)
        float target{0.0f};     // m: the radius it is spreading toward (kept by step)
    };

    // Liquid that ran down to the floor: where it lands and how much.
    struct WallDrain {
        glm::vec3 position{0.0f};
        float volume{0.0f};
    };

    class WallRuns {
    public:
        [[nodiscard]] const WallRunSettings &settings() const noexcept { return settings_; }
        void setSettings(const WallRunSettings &settings);

        // Surfaces facing up or down at least this much are not walls.
        static constexpr float kWallNormal = 0.7f;

        // Liquid of `volume` m^3 arriving at `position` on a wall facing
        // `normal`, moving at `velocity` (relative to it), with the floor
        // `drop` metres below. Joins the run it lands in, else starts a new
        // one (the least goes when full). False (nothing taken) when the
        // surface is not a wall.
        bool deposit(glm::vec3 position, glm::vec3 normal, glm::vec3 velocity, float volume, std::uint64_t body,
                     float drop = std::numeric_limits<float>::infinity());
        // Spreads, runs and dries every run by `seconds`; what reached the
        // floor beyond what the wall holds is appended to `drains` (and left
        // the runs); runs that dried away are removed.
        void step(float seconds, std::vector<WallDrain> &drains);
        void clear() { runs_.clear(); }
        // Every run on `body` gone (the part was destroyed).
        void removeBody(std::uint64_t body);

        [[nodiscard]] std::span<const WallRun> runs() const noexcept { return runs_; }
        [[nodiscard]] std::size_t size() const noexcept { return runs_.size(); }
        // m^3 of liquid on the walls (dried runs hold none).
        [[nodiscard]] double liquidVolume() const noexcept;
        // m^3 that dried off the walls (evaporated) since construction.
        [[nodiscard]] double evaporated() const noexcept { return evaporated_; }

        // 0 fresh .. 1 dry.
        [[nodiscard]] float dryness(const WallRun &run) const noexcept;
        // Thickness of the film now (m): thinning as it dries.
        [[nodiscard]] float thickness(const WallRun &run) const noexcept;
        // The width of the streak down the wall (m).
        [[nodiscard]] static float runWidth(const WallRun &run) noexcept;
        // What the wall holds round a landing (m^3) before the rest runs.
        [[nodiscard]] float hold(const WallRun &run) const noexcept;
        // What the streak of `length` holds as a film (m^3).
        [[nodiscard]] float runHold(const WallRun &run, float length) const noexcept;

    private:
        [[nodiscard]] float targetRadius(const WallRun &run) const noexcept;
        void evictLeast();

        WallRunSettings settings_;
        std::vector<WallRun> runs_;
        std::uint32_t seed_{0x2545f491u};
        double evaporated_{0.0};
    };
}

#endif // YORK_ENGINE_FLUID_WALL_RUNS_HXX
