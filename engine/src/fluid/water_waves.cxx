#include "engine/fluid/water_waves.hxx"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace york::engine::fluid {
    namespace {
        // A small deterministic generator (splitmix32) so a seed gives the
        // same sea on every machine.
        struct Random {
            std::uint32_t state;
            float next() noexcept {
                state += 0x9e3779b9u;
                std::uint32_t z = state;
                z = (z ^ (z >> 16)) * 0x85ebca6bu;
                z = (z ^ (z >> 13)) * 0xc2b2ae35u;
                z ^= z >> 16;
                return static_cast<float>(z >> 8) * (1.0f / 16777216.0f); // [0, 1)
            }
        };

        // JONSWAP spectral density S(w) (m^2 s/rad) for wind speed U at
        // fetch F, with peak frequency wp.
        float jonswap(const float w, const float wind, const float fetch, const float peak) noexcept {
            constexpr float g = WaveField::kGravity;
            constexpr float gamma = 3.3f;
            const float alpha = 0.076f * std::pow(wind * wind / (fetch * g), 0.22f);
            const float sigma = w <= peak ? 0.07f : 0.09f;
            const float r = std::exp(-(w - peak) * (w - peak) / (2.0f * sigma * sigma * peak * peak));
            return alpha * g * g / std::pow(w, 5.0f) * std::exp(-1.25f * std::pow(peak / w, 4.0f)) *
                   std::pow(gamma, r);
        }
    }

    float waveNumber(const float omega, const float depth) noexcept {
        constexpr float g = WaveField::kGravity;
        float k = omega * omega / g; // deep-water start
        const float d = std::max(depth, 1.0e-3f);
        for (int i = 0; i < 8; ++i) {
            const float t = std::tanh(k * d);
            const float f = g * k * t - omega * omega;
            const float slope = g * t + g * k * d * (1.0f - t * t);
            if (slope <= 0.0f) break;
            k = std::max(k - f / slope, 1.0e-6f);
        }
        return k;
    }

    WaveField::WaveField(const WaveSettings &settings) : settings_{settings} {
        const float wind = std::max(settings.windSpeed, 0.0f);
        if (wind < 0.05f) return; // flat
        const float fetch = std::max(settings.fetch, 100.0f);
        constexpr float g = kGravity;
        // Peak frequency (Hasselmann et al. 1973): wp = 22 (g^2 / (U F))^(1/3).
        const float peak = 22.0f * std::cbrt(g * g / (wind * fetch));
        peakPeriod_ = 2.0f * std::numbers::pi_v<float> / peak;

        // Frequencies log-spaced from 0.6 wp (long swell) to 5 wp (short
        // chop, where the spectrum has fallen away): each owns the band
        // between its neighbours' midpoints.
        constexpr float low = 0.6f, high = 5.0f;
        const float ratio = std::pow(high / low, 1.0f / static_cast<float>(kWaveCount - 1));
        Random random{settings.seed * 2654435761u + 12345u};
        const float depth = std::max(settings.depth, 0.05f);
        const float windAngle = settings.windDirection;
        for (int i = 0; i < kWaveCount; ++i) {
            const float w = peak * low * std::pow(ratio, static_cast<float>(i));
            const float wLow = w / std::sqrt(ratio);
            const float wHigh = w * std::sqrt(ratio);
            const float s = jonswap(w, wind, fetch, peak);
            float a = std::sqrt(2.0f * s * (wHigh - wLow)) * settings.amplitudeScale;
            const float k = waveNumber(w, depth);
            // A wave steeper than ~1/7 breaks; a wave taller than 0.78 of
            // the water's depth has broken already.
            a = std::min(a, 0.07f / k);
            a = std::min(a, 0.39f * depth);
            // Direction: cos^2 spread about the wind, found by rejection.
            float theta = 0.0f;
            for (int tries = 0; tries < 16; ++tries) {
                const float candidate = (random.next() - 0.5f) * std::numbers::pi_v<float>;
                const float c = std::cos(candidate);
                if (random.next() <= c * c) {
                    theta = candidate;
                    break;
                }
            }
            const float angle = windAngle + theta;
            amplitude_[i] = a;
            omega_[i] = w;
            wavenumber_[i] = k;
            wavevector_[i] = glm::vec2{std::cos(angle), std::sin(angle)} * k;
            phase_[i] = random.next() * 2.0f * std::numbers::pi_v<float>;
        }
        // Shoaling: energy flux is conserved, so a ~ sqrt(cg_deep / cg(d)),
        // cg = (w / k) (1 + 2kd / sinh 2kd) / 2; then the breaking limit.
        const auto groupSpeed = [](const float w, const float d) {
            const float k = waveNumber(w, d);
            const float kd2 = std::min(2.0f * k * d, 40.0f);
            return 0.5f * (w / k) * (1.0f + kd2 / std::sinh(kd2));
        };
        // The breaking limit is on the sea's height as a whole (the waves add),
        // so each wave's share of it is its share of the total amplitude.
        float total = 0.0f;
        for (const float a : amplitude_) total += a;
        for (int i = 0; i < kWaveCount; ++i) {
            const float deep = groupSpeed(omega_[i], depth);
            for (int step = 0; step <= kShoalSteps; ++step) {
                const float f = static_cast<float>(step) / static_cast<float>(kShoalSteps);
                const float d = kShoalMin * std::pow(depth / kShoalMin, f); // log from min to depth
                float factor = depth > kShoalMin ? std::sqrt(deep / groupSpeed(omega_[i], d)) : 1.0f;
                if (amplitude_[i] > 0.0f) factor = std::min(factor, 0.39f * d / total);
                shoal_[i][static_cast<std::size_t>(step)] = std::max(factor, 0.0f);
            }
        }
    }

    void WaveField::shoalFactors(const float localDepth, std::array<float, kWaveCount> &out) const noexcept {
        const float depth = std::max(settings_.depth, 0.05f);
        if (localDepth >= depth || depth <= kShoalMin) {
            out.fill(1.0f);
            return;
        }
        if (localDepth <= 0.0f) {
            out.fill(0.0f);
            return;
        }
        const float f = std::clamp(std::log(std::max(localDepth, kShoalMin) / kShoalMin) / std::log(depth / kShoalMin), 0.0f, 1.0f);
        const float at = f * static_cast<float>(kShoalSteps);
        const int lo = std::min(static_cast<int>(at), kShoalSteps - 1);
        const float u = at - static_cast<float>(lo);
        for (int i = 0; i < kWaveCount; ++i) {
            const auto &row = shoal_[i];
            float factor = row[static_cast<std::size_t>(lo)] + (row[static_cast<std::size_t>(lo) + 1] - row[static_cast<std::size_t>(lo)]) * u;
            // Below the table's floor the breaking limit keeps falling to nothing.
            if (localDepth < kShoalMin) factor *= localDepth / kShoalMin;
            out[i] = factor;
        }
    }

    float WaveField::height(const float x, const float z, const float t, const float localDepth) const noexcept {
        float h = 0.0f;
        std::array<float, kWaveCount> factor;
        shoalFactors(localDepth, factor);
        for (int i = 0; i < kWaveCount; ++i) {
            if (amplitude_[i] == 0.0f) continue;
            h += amplitude_[i] * factor[i] * std::cos(wavevector_[i].x * x + wavevector_[i].y * z - omega_[i] * t + phase_[i]);
        }
        return h;
    }

    WaveField::Sample WaveField::sample(const float x, const float z, const float t, const float localDepth) const noexcept {
        Sample out;
        float dx = 0.0f, dz = 0.0f;
        std::array<float, kWaveCount> factor;
        shoalFactors(localDepth, factor);
        for (int i = 0; i < kWaveCount; ++i) {
            if (amplitude_[i] == 0.0f) continue;
            const float a = amplitude_[i] * factor[i];
            const float arg = wavevector_[i].x * x + wavevector_[i].y * z - omega_[i] * t + phase_[i];
            out.height += a * std::cos(arg);
            const float slope = -a * std::sin(arg);
            dx += slope * wavevector_[i].x;
            dz += slope * wavevector_[i].y;
        }
        out.normal = glm::normalize(glm::vec3{-dx, 1.0f, -dz});
        return out;
    }

    glm::vec3 WaveField::velocity(const float x, const float y, const float z, const float t) const noexcept {
        glm::vec3 v{0.0f};
        const float depth = std::max(settings_.depth, 0.05f);
        for (int i = 0; i < kWaveCount; ++i) {
            if (amplitude_[i] == 0.0f) continue;
            const float k = wavenumber_[i];
            const float arg = wavevector_[i].x * x + wavevector_[i].y * z - omega_[i] * t + phase_[i];
            // Orbital motion decays with depth below the rest level (y <= 0),
            // as cosh(k (y + d)) / sinh(k d), written to stay finite.
            const float below = std::clamp(y, -depth, 0.0f);
            const float kd = k * depth;
            float horizontal, vertical;
            if (kd > 12.0f) {
                horizontal = vertical = std::exp(k * below);
            } else {
                horizontal = std::cosh(k * (below + depth)) / std::sinh(kd);
                vertical = std::sinh(k * (below + depth)) / std::sinh(kd);
            }
            const float along = amplitude_[i] * omega_[i] * horizontal * std::cos(arg);
            const glm::vec2 direction = wavevector_[i] / k;
            v.x += along * direction.x;
            v.z += along * direction.y;
            v.y += amplitude_[i] * omega_[i] * vertical * std::sin(arg);
        }
        return v;
    }

    float WaveField::significantHeight() const noexcept {
        float m0 = 0.0f;
        for (int i = 0; i < kWaveCount; ++i) m0 += 0.5f * amplitude_[i] * amplitude_[i];
        return 4.0f * std::sqrt(m0);
    }

    float WaveField::maxHeight() const noexcept {
        float sum = 0.0f;
        for (const float a : amplitude_) sum += a;
        return sum;
    }

    float WaveField::wavelengthOf(const int component) const noexcept {
        return wavenumber_[component] > 0.0f ? 2.0f * std::numbers::pi_v<float> / wavenumber_[component] : 0.0f;
    }
}
