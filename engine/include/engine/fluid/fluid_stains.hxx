#ifndef YORK_ENGINE_FLUID_STAINS_HXX
#define YORK_ENGINE_FLUID_STAINS_HXX

#include <cstdint>
#include <span>
#include <vector>

#include <glm/glm.hpp>

// YorkFluid's surface layer: liquid that has landed on something that stays
// put (a floor, a wall, the terrain) stops being particles and becomes a
// stain, a film of a known volume lying on that surface. A stain spreads out
// to the area its volume covers at the liquid's film thickness, runs down a
// wall when it holds more than the wall can, and dries (blood leaves a dark
// residue, water evaporates away). Its outline is not stored: the renderer
// grows it from the stain's seed, so every stain has its own shape.
//
// Pure data and arithmetic, no rendering or world: unit-testable alone.
namespace york::engine::fluid {
    struct StainSettings {
        float filmThickness{0.0012f}; // m: how thin a little of the liquid spreads (blood ~1.2 mm,
                                      // water ~0.8); a pool stands deeper as it holds more, up
                                      // to kPoolDepth times this
        float spreadTime{1.2f};       // s: how quickly a landing spreads to its full area
        float dryTime{90.0f};         // s until dry (0: never)
        float residue{1.0f};          // 0..1 of the film left once dry (blood 1, water 0)
        float runSpeed{0.25f};        // m/s a full run creeps down a wall
        float splashSpeed{2.5f};      // m/s into a surface past which a landing splatters
        std::uint32_t maxStains{1024};
    };

    struct Stain {
        glm::vec3 position{0.0f};
        glm::vec3 normal{0.0f, 1.0f, 0.0f};
        // In the surface: the way the landing was going (a splat stretches
        // and throws its satellites this way), or straight down a wall.
        glm::vec3 along{0.0f, 0.0f, 1.0f};
        float volume{0.0f};     // m^3 of liquid in it
        float radius{0.0f};     // m across, now (grows toward its volume's area)
        float elongation{1.0f}; // >= 1: length over width
        float splash{0.0f};     // 0..1: how hard it landed (crown spikes, satellites)
        float age{0.0f};        // s since its last fresh liquid
        float runLength{0.0f};  // m it has run down a wall
        std::uint32_t seed{0};
        std::uint64_t body{0};  // the surface's body (0: terrain)
        bool wall{false};
        float target{0.0f};     // m: the radius it is spreading toward (kept by step)
    };

    class StainField {
    public:
        [[nodiscard]] const StainSettings &settings() const noexcept { return settings_; }
        void setSettings(const StainSettings &settings);

        // Liquid of `volume` m^3 arriving at `position` on a surface facing
        // `normal`, moving at `velocity` (relative to the surface). Joins the
        // stain it lands in, else starts a new one (the oldest goes when the
        // field is full).
        void deposit(glm::vec3 position, glm::vec3 normal, glm::vec3 velocity, float volume, std::uint64_t body);
        // Spreads, runs and dries every stain by `seconds`; removes those
        // that dried away.
        void step(float seconds);
        void clear() { stains_.clear(); }
        // Every stain lying on `body` gone (the part was destroyed).
        void removeBody(std::uint64_t body);

        [[nodiscard]] std::span<const Stain> stains() const noexcept { return stains_; }
        [[nodiscard]] std::size_t size() const noexcept { return stains_.size(); }

        // How deep `volume` stands once spread (m): a drop's film, a pool
        // deeper, levelling off at kPoolDepth films (surface tension holds a
        // puddle a few millimetres deep however much is in it).
        static constexpr float kPoolDepth = 4.0f;
        [[nodiscard]] float depthFor(float volume) const noexcept;
        // The film's area at full spread (m^2) for `volume`.
        [[nodiscard]] float areaFor(float volume) const noexcept;
        // 0 fresh .. 1 dry.
        [[nodiscard]] float dryness(const Stain &stain) const noexcept;
        // Thickness of the film now (m): thinning as it evaporates.
        [[nodiscard]] float thickness(const Stain &stain) const noexcept;
        // The width of a run down a wall from this stain (m).
        [[nodiscard]] static float runWidth(const Stain &stain) noexcept;

    private:
        [[nodiscard]] float targetRadius(const Stain &stain) const noexcept;
        [[nodiscard]] float wallHold(const Stain &stain) const noexcept;
        void evictLeast();

        StainSettings settings_;
        std::vector<Stain> stains_;
        std::uint32_t seed_{0x2545f491u};
    };
}

#endif // YORK_ENGINE_FLUID_STAINS_HXX
