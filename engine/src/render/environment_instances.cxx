#include "engine/render/environment_instances.hxx"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <utility>
#include <vector>

namespace york::engine {
    namespace {
        float checked(const float value, const float low, const float high, const char *what) {
            if (!std::isfinite(value) || value < low || value > high)
                throw std::invalid_argument(std::string{what} + " must be between " + std::to_string(low) +
                                            " and " + std::to_string(high));
            return value;
        }

        glm::vec3 checkedColor(const glm::vec3 color, const char *what) {
            for (int i = 0; i < 3; ++i)
                if (!std::isfinite(color[i]) || color[i] < 0.0f)
                    throw std::invalid_argument(std::string{what} + " must be finite and not negative");
            return color;
        }
    }

    SkyInstance::SkyInstance(std::string name) : Instance{{}, InstanceType::Nothing, std::move(name)} {}
    void SkyInstance::setClockTime(const float hours) {
        if (!std::isfinite(hours))
            throw std::invalid_argument("ClockTime must be finite");
        // Any hour is accepted and wrapped into one day.
        clockTime_ = std::fmod(std::fmod(hours, 24.0f) + 24.0f, 24.0f);
    }
    void SkyInstance::setGeographicLatitude(const float degrees) { latitude_ = checked(degrees, -90.0f, 90.0f, "GeographicLatitude"); }
    void SkyInstance::setDayOfYear(const float day) { dayOfYear_ = checked(day, 1.0f, 366.0f, "DayOfYear"); }
    void SkyInstance::setDayLength(const float minutes) { dayLength_ = checked(minutes, 0.0f, 1.0e6f, "DayLength"); }
    void SkyInstance::setMoonPhase(const float phase) { moonPhase_ = checked(phase, 0.0f, 1.0f, "MoonPhase"); }
    void SkyInstance::setSunBrightness(const float value) { sunBrightness_ = checked(value, 0.0f, 1.0e4f, "SunBrightness"); }
    void SkyInstance::setMoonBrightness(const float value) { moonBrightness_ = checked(value, 0.0f, 1.0e3f, "MoonBrightness"); }
    void SkyInstance::setStarBrightness(const float value) { starBrightness_ = checked(value, 0.0f, 100.0f, "StarBrightness"); }
    void SkyInstance::setSunAngularSize(const float degrees) { sunAngularSize_ = checked(degrees, 0.05f, 20.0f, "SunAngularSize"); }
    void SkyInstance::setMoonAngularSize(const float degrees) { moonAngularSize_ = checked(degrees, 0.05f, 20.0f, "MoonAngularSize"); }
    void SkyInstance::setAmbientIntensity(const float value) { ambientIntensity_ = checked(value, 0.0f, 100.0f, "AmbientIntensity"); }
    void SkyInstance::setShadowDistance(const float metres) { shadowDistance_ = checked(metres, 1.0f, 10000.0f, "ShadowDistance"); }

    AtmosphereInstance::AtmosphereInstance(std::string name) : Instance{{}, InstanceType::Nothing, std::move(name)} {}
    void AtmosphereInstance::setDensity(const float value) { density_ = checked(value, 0.0f, 100.0f, "Density"); }
    void AtmosphereInstance::setHaze(const float value) { haze_ = checked(value, 0.0f, 100.0f, "Haze"); }
    void AtmosphereInstance::setGlare(const float value) { glare_ = checked(value, 0.0f, 0.99f, "Glare"); }
    void AtmosphereInstance::setFogDensity(const float value) { fogDensity_ = checked(value, 0.0f, 10.0f, "FogDensity"); }
    void AtmosphereInstance::setFogHeightFalloff(const float value) { fogHeightFalloff_ = checked(value, 0.0f, 10.0f, "FogHeightFalloff"); }
    void AtmosphereInstance::setFogBaseHeight(const float metres) {
        if (!std::isfinite(metres))
            throw std::invalid_argument("FogBaseHeight must be finite");
        fogBaseHeight_ = metres;
    }
    void AtmosphereInstance::setFogColor(const glm::vec3 color) { fogColor_ = checkedColor(color, "FogColor"); }
    void AtmosphereInstance::setLightShafts(const float value) { lightShafts_ = checked(value, 0.0f, 100.0f, "LightShafts"); }
    void AtmosphereInstance::setFogDistance(const float metres) { fogDistance_ = checked(metres, 1.0f, 10000.0f, "FogDistance"); }
    void AtmosphereInstance::setLampGlow(const float value) { lampGlow_ = checked(value, 0.0f, 100.0f, "LampGlow"); }
    void AtmosphereInstance::setWetness(const float value) { wetness_ = checked(value, 0.0f, 1.0f, "Wetness"); }
    void AtmosphereInstance::setRain(const float value) { rain_ = checked(value, 0.0f, 1.0f, "Rain"); }

    std::shared_ptr<const render::ProbeVolume> decodeLightProbes(const std::string_view base64) {
        std::vector<std::uint8_t> bytes;
        bytes.reserve(base64.size() / 4 * 3);
        std::uint32_t bits = 0;
        int held = 0;
        for (const char c : base64) {
            int value;
            if (c >= 'A' && c <= 'Z') value = c - 'A';
            else if (c >= 'a' && c <= 'z') value = c - 'a' + 26;
            else if (c >= '0' && c <= '9') value = c - '0' + 52;
            else if (c == '+') value = 62;
            else if (c == '/') value = 63;
            else if (c == '=') break;
            else throw std::invalid_argument("light probe data is not base64");
            bits = bits << 6 | static_cast<std::uint32_t>(value);
            held += 6;
            if (held >= 8) {
                held -= 8;
                bytes.push_back(static_cast<std::uint8_t>(bits >> held));
            }
        }
        std::size_t at = 0;
        const auto read = [&]<typename T>(T &out) {
            if (bytes.size() - at < sizeof(T))
                throw std::invalid_argument("light probe data is cut short");
            std::memcpy(&out, bytes.data() + at, sizeof(T));
            at += sizeof(T);
        };
        std::array<char, 4> magic{};
        read(magic);
        if (magic != std::array{'Y', 'L', 'P', '1'})
            throw std::invalid_argument("not light probe data");
        auto volume = std::make_shared<render::ProbeVolume>();
        std::array<std::uint16_t, 3> size{};
        std::uint16_t lamps = 0;
        read(size);
        read(volume->origin);
        read(volume->spacing);
        read(lamps);
        // 256 along an axis: also what every GPU's 3D images hold with the
        // three colour grids stacked in z.
        for (const std::uint16_t n : size)
            if (n == 0 || n > 256)
                throw std::invalid_argument("light probe grid must be 1 to 256 along each axis");
        if (!std::isfinite(volume->spacing) || volume->spacing <= 0.0f)
            throw std::invalid_argument("light probe spacing must be positive");
        volume->size = {size[0], size[1], size[2]};
        const std::size_t count = std::size_t{size[0]} * size[1] * size[2];
        for (std::uint16_t i = 0; i < lamps; ++i) {
            render::ProbeVolume::Lamp lamp;
            float scale = 0.0f;
            read(lamp.position);
            read(scale);
            if (bytes.size() - at < count * 12)
                throw std::invalid_argument("light probe data is cut short");
            lamp.probes.resize(count);
            for (auto &probe : lamp.probes)
                for (glm::vec4 &channel : probe)
                    for (int k = 0; k < 4; ++k) {
                        const float v = static_cast<float>(static_cast<std::int8_t>(bytes[at++])) / 127.0f;
                        channel[k] = v * std::abs(v) * scale;
                    }
            volume->lamps.push_back(std::move(lamp));
        }
        return volume;
    }

    LightProbesInstance::LightProbesInstance(std::string name) : Instance{{}, InstanceType::Nothing, std::move(name)} {}
    void LightProbesInstance::setStrength(const float value) { strength_ = checked(value, 0.0f, 10.0f, "Strength"); }
    void LightProbesInstance::setData(std::string text) {
        volume_ = text.empty() ? nullptr : decodeLightProbes(text);
        data_ = std::move(text);
    }

    CloudsInstance::CloudsInstance(std::string name) : Instance{{}, InstanceType::Nothing, std::move(name)} {}
    void CloudsInstance::setCover(const float value) { cover_ = checked(value, 0.0f, 1.0f, "Cover"); }
    void CloudsInstance::setDensity(const float value) { density_ = checked(value, 0.0f, 10.0f, "Density"); }
    void CloudsInstance::setAltitude(const float metres) { altitude_ = checked(metres, 0.0f, 20000.0f, "Altitude"); }
    void CloudsInstance::setThickness(const float metres) { thickness_ = checked(metres, 10.0f, 20000.0f, "Thickness"); }
    void CloudsInstance::setColor(const glm::vec3 color) { color_ = checkedColor(color, "Color"); }
}
