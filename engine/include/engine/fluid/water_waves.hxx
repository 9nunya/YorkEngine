#ifndef YORK_ENGINE_FLUID_WATER_WAVES_HXX
#define YORK_ENGINE_FLUID_WATER_WAVES_HXX

#include <array>
#include <cstdint>

#include <glm/glm.hpp>

// The CPU mirror of a water body's waves (YorkFluid plan, P10 and decision
// D2): a sum of linear waves drawn from a JONSWAP spectrum, so gameplay (a
// boat, a swimmer, a floating crate) gets the water's height, slope and
// current at any point without a GPU, deterministically, and the GPU ocean
// (when it exists) is driven by the same spectrum.
//
// Each of the kWaveCount components is a plane wave
//     eta = a cos(k . x - w t + phase)
// with the finite-depth dispersion w^2 = g k tanh(k d), so swell outruns
// chop and shallow water slows every wave (the shallow-water limit, where
// all waves travel at sqrt(g d), is what the height field takes over near a
// shore). Amplitudes are a_i = sqrt(2 S(w_i) dw_i) for the JONSWAP spectrum
// S, whose peak and energy follow from the wind speed and fetch; each
// component's direction is spread about the wind's by cos^2.
//
// Pure data and arithmetic, no World or GPU: unit-testable alone.
namespace york::engine::fluid {
    struct WaveSettings {
        float windSpeed{8.0f};      // m/s at 10 m height (0 = flat water)
        float windDirection{0.0f};  // radians from +X toward +Z: where the wind blows to
        float fetch{50000.0f};      // m of open water the wind has blown over
        float depth{1000.0f};       // m of water under the surface (sets dispersion)
        float amplitudeScale{1.0f}; // artistic multiplier on every wave's height
        std::uint32_t seed{1};      // phases and directions
    };

    class WaveField {
    public:
        static constexpr int kWaveCount = 16;
        static constexpr float kGravity = 9.80665f;

        WaveField() = default;
        explicit WaveField(const WaveSettings &settings);

        [[nodiscard]] const WaveSettings &settings() const noexcept { return settings_; }

        // Height of the surface above its rest level at (x, z), time t.
        //
        // `localDepth` is how deep the water is right here, when that is less
        // than the depth the field was made for (a beach): every wave's height
        // follows linear shoaling, a ~ sqrt(cg_deep / cg(d)) (it grows as the
        // water shallows), and is held under the breaking limit 0.39 d (a
        // wave taller than 0.78 of the depth has broken), so the surface
        // flattens to the shoreline. Wavelength and direction are not
        // refracted. The default is the field's own depth (no shoaling).
        static constexpr float kDeep = 1.0e30f;
        [[nodiscard]] float height(float x, float z, float t, float localDepth = kDeep) const noexcept;
        // Height and the upward unit normal.
        struct Sample {
            float height{0.0f};
            glm::vec3 normal{0.0f, 1.0f, 0.0f};
        };
        [[nodiscard]] Sample sample(float x, float z, float t, float localDepth = kDeep) const noexcept;
        // Velocity of the water itself at world height `y` below or above
        // the rest level (orbital motion, decaying with depth), at (x, z).
        [[nodiscard]] glm::vec3 velocity(float x, float y, float z, float t) const noexcept;

        // Significant wave height 4 sqrt(m0) of the sum (m): the mean of the
        // highest third of waves, what a sea state is quoted as.
        [[nodiscard]] float significantHeight() const noexcept;
        // The most the surface can rise or fall from rest (the sum of the
        // amplitudes): a bound for quick rejection.
        [[nodiscard]] float maxHeight() const noexcept;
        // Peak wave period (s) and the length (m) of the wave at the spectrum's peak.
        [[nodiscard]] float peakPeriod() const noexcept { return peakPeriod_; }
        [[nodiscard]] float wavelengthOf(int component) const noexcept;
        [[nodiscard]] float amplitudeOf(int component) const noexcept { return amplitude_[component]; }
        [[nodiscard]] float angularFrequencyOf(int component) const noexcept { return omega_[component]; }

    private:
        WaveSettings settings_{};
        std::array<float, kWaveCount> amplitude_{};
        std::array<float, kWaveCount> omega_{};
        std::array<float, kWaveCount> phase_{};
        std::array<glm::vec2, kWaveCount> wavevector_{}; // k (rad/m) in x, z
        std::array<float, kWaveCount> wavenumber_{};
        float peakPeriod_{0.0f};
        // Shoaling factor per wave by log depth, from the field's depth down
        // to kShoalMin (1 at and below the field's depth).
        static constexpr int kShoalSteps = 48;
        static constexpr float kShoalMin = 0.02f;
        std::array<std::array<float, kShoalSteps + 1>, kWaveCount> shoal_{};
        void shoalFactors(float localDepth, std::array<float, kWaveCount> &out) const noexcept;
    };

    // Wave number k of angular frequency w in water `depth` metres deep:
    // the root of w^2 = g k tanh(k depth) (Newton, a few steps).
    [[nodiscard]] float waveNumber(float omega, float depth) noexcept;
}

#endif // YORK_ENGINE_FLUID_WATER_WAVES_HXX
