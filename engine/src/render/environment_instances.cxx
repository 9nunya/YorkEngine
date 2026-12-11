#include "engine/render/environment_instances.hxx"

#include <cmath>
#include <stdexcept>
#include <utility>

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

    CloudsInstance::CloudsInstance(std::string name) : Instance{{}, InstanceType::Nothing, std::move(name)} {}
    void CloudsInstance::setCover(const float value) { cover_ = checked(value, 0.0f, 1.0f, "Cover"); }
    void CloudsInstance::setDensity(const float value) { density_ = checked(value, 0.0f, 10.0f, "Density"); }
    void CloudsInstance::setAltitude(const float metres) { altitude_ = checked(metres, 0.0f, 20000.0f, "Altitude"); }
    void CloudsInstance::setThickness(const float metres) { thickness_ = checked(metres, 10.0f, 20000.0f, "Thickness"); }
    void CloudsInstance::setColor(const glm::vec3 color) { color_ = checkedColor(color, "Color"); }
}
