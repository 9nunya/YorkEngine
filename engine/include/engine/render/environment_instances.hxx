#ifndef YORK_ENGINE_ENVIRONMENT_INSTANCES_HXX
#define YORK_ENGINE_ENVIRONMENT_INSTANCES_HXX

#include <memory>
#include <string>
#include <string_view>

#include <glm/glm.hpp>

#include "engine/core/instance.hxx"
#include "render/render_frame.hxx"

namespace york::engine {
    // The physically based sky, with a sun and moon placed by the time of
    // day, latitude and day of the year. Put one in the World: it lights the
    // scene (a shadowed sun or moon light, and sky light on every surface),
    // and the World's flat ambient colour is no longer added.
    class SkyInstance final : public Instance {
    public:
        explicit SkyInstance(std::string name = "Sky");

        // Hours, 0-24 (12 is noon). Advances by itself when DayLength > 0.
        [[nodiscard]] float clockTime() const noexcept { return clockTime_; }
        void setClockTime(float hours);
        // Degrees north (negative south). Sets the height of the sun's path.
        [[nodiscard]] float geographicLatitude() const noexcept { return latitude_; }
        void setGeographicLatitude(float degrees);
        // 1-365: the season (172 is the northern summer solstice).
        [[nodiscard]] float dayOfYear() const noexcept { return dayOfYear_; }
        void setDayOfYear(float day);
        // Real minutes for a whole in-game day; 0 holds the time still.
        [[nodiscard]] float dayLength() const noexcept { return dayLength_; }
        void setDayLength(float minutes);
        // 0 new moon, 0.5 full moon. The moon trails the sun by this much of
        // a day, so its lit side always faces the sun.
        [[nodiscard]] float moonPhase() const noexcept { return moonPhase_; }
        void setMoonPhase(float phase);

        [[nodiscard]] float sunBrightness() const noexcept { return sunBrightness_; }
        void setSunBrightness(float value);
        [[nodiscard]] float moonBrightness() const noexcept { return moonBrightness_; }
        void setMoonBrightness(float value);
        [[nodiscard]] float starBrightness() const noexcept { return starBrightness_; }
        void setStarBrightness(float value);
        // Degrees across the disc.
        [[nodiscard]] float sunAngularSize() const noexcept { return sunAngularSize_; }
        void setSunAngularSize(float degrees);
        [[nodiscard]] float moonAngularSize() const noexcept { return moonAngularSize_; }
        void setMoonAngularSize(float degrees);
        // How strongly the sky lights surfaces (diffuse and reflections).
        [[nodiscard]] float ambientIntensity() const noexcept { return ambientIntensity_; }
        void setAmbientIntensity(float value);
        // Metres around the camera that sun and moon shadows cover.
        [[nodiscard]] float shadowDistance() const noexcept { return shadowDistance_; }
        void setShadowDistance(float metres);

    private:
        float clockTime_{14.0f};
        float latitude_{41.7f};
        float dayOfYear_{172.0f};
        float dayLength_{0.0f};
        float moonPhase_{0.5f};
        float sunBrightness_{3.0f};
        float moonBrightness_{0.15f};
        float starBrightness_{1.0f};
        float sunAngularSize_{1.4f};
        float moonAngularSize_{1.2f};
        float ambientIntensity_{1.0f};
        float shadowDistance_{40.0f};
    };

    // Air and haze: the colour of the sky, the glow around the sun, and
    // ground fog with light shafts through it.
    class AtmosphereInstance final : public Instance {
    public:
        explicit AtmosphereInstance(std::string name = "Atmosphere");

        // Air (blue sky) scattering, 1 = Earth.
        [[nodiscard]] float density() const noexcept { return density_; }
        void setDensity(float value);
        // Aerosols: whiter sky and a wider glow around the sun.
        [[nodiscard]] float haze() const noexcept { return haze_; }
        void setHaze(float value);
        // 0..0.99: how tightly the haze glows around the sun.
        [[nodiscard]] float glare() const noexcept { return glare_; }
        void setGlare(float value);
        // Fog extinction per metre at FogBaseHeight (0.01 is a light mist).
        [[nodiscard]] float fogDensity() const noexcept { return fogDensity_; }
        void setFogDensity(float value);
        // Per metre: how fast the fog thins with height.
        [[nodiscard]] float fogHeightFalloff() const noexcept { return fogHeightFalloff_; }
        void setFogHeightFalloff(float value);
        [[nodiscard]] float fogBaseHeight() const noexcept { return fogBaseHeight_; }
        void setFogBaseHeight(float metres);
        [[nodiscard]] const glm::vec3 &fogColor() const noexcept { return fogColor_; }
        void setFogColor(glm::vec3 color);
        // Strength of sun shafts through the fog (0 off).
        [[nodiscard]] float lightShafts() const noexcept { return lightShafts_; }
        void setLightShafts(float value);
        // Metres of fog that are ray marched (shadowed); beyond it is smooth.
        [[nodiscard]] float fogDistance() const noexcept { return fogDistance_; }
        void setFogDistance(float metres);
        // How brightly the fog glows around lamps (0 off). Needs FogDensity.
        [[nodiscard]] float lampGlow() const noexcept { return lampGlow_; }
        void setLampGlow(float value);
        // 0..1: how rained-on the ground under the open sky is. Damp stone
        // darkens and shines first, then water stands in the low places.
        [[nodiscard]] float wetness() const noexcept { return wetness_; }
        void setWetness(float value);
        // 0..1: how hard drops are falling into that water (its ripples).
        [[nodiscard]] float rain() const noexcept { return rain_; }
        void setRain(float value);

    private:
        float density_{1.0f};
        float haze_{1.0f};
        float glare_{0.8f};
        float fogDensity_{0.0f};
        float fogHeightFalloff_{0.05f};
        float fogBaseHeight_{0.0f};
        glm::vec3 fogColor_{1.0f};
        float lightShafts_{1.0f};
        float fogDistance_{250.0f};
        float lampGlow_{1.0f};
        float wetness_{0.0f};
        float rain_{0.0f};
    };

    // Lamp light that has bounced round a closed place, baked beforehand on a
    // grid of probes. Each lamp is baked apart and follows the Light standing
    // where it stood, so switching or flickering that takes its bounce along.
    class LightProbesInstance final : public Instance {
    public:
        explicit LightProbesInstance(std::string name = "LightProbes");

        [[nodiscard]] bool enabled() const noexcept { return enabled_; }
        void setEnabled(bool enabled) { enabled_ = enabled; }
        [[nodiscard]] float strength() const noexcept { return strength_; }
        void setStrength(float value);
        // The bake, as base64 text (see decodeLightProbes); empty for none.
        // Throws std::invalid_argument on text that is not one.
        [[nodiscard]] const std::string &data() const noexcept { return data_; }
        void setData(std::string text);
        [[nodiscard]] const std::shared_ptr<const render::ProbeVolume> &volume() const noexcept { return volume_; }

    private:
        bool enabled_{true};
        float strength_{1.0f};
        std::string data_;
        std::shared_ptr<const render::ProbeVolume> volume_;
    };

    // Reads a bake: "YLP1", u16 size[3], f32 origin[3], f32 spacing, u16 lamps,
    // then per lamp f32 position[3], f32 scale and twelve i8 per probe (red's
    // even light and lean along x, y, z, then green's, then blue's), each
    // sign(v) * sqrt(|v| / scale) * 127. Little endian.
    [[nodiscard]] std::shared_ptr<const render::ProbeVolume> decodeLightProbes(std::string_view base64);

    // A layer of volumetric clouds, drifting with the World's GlobalWind.
    class CloudsInstance final : public Instance {
    public:
        explicit CloudsInstance(std::string name = "Clouds");

        [[nodiscard]] bool enabled() const noexcept { return enabled_; }
        void setEnabled(bool enabled) { enabled_ = enabled; }
        // Fraction of the sky covered, 0 clear to 1 overcast.
        [[nodiscard]] float cover() const noexcept { return cover_; }
        void setCover(float value);
        // How thick and dark the clouds are.
        [[nodiscard]] float density() const noexcept { return density_; }
        void setDensity(float value);
        // Metres: the base of the layer, and its depth.
        [[nodiscard]] float altitude() const noexcept { return altitude_; }
        void setAltitude(float metres);
        [[nodiscard]] float thickness() const noexcept { return thickness_; }
        void setThickness(float metres);
        [[nodiscard]] const glm::vec3 &color() const noexcept { return color_; }
        void setColor(glm::vec3 color);

    private:
        bool enabled_{true};
        float cover_{0.5f};
        float density_{0.6f};
        float altitude_{1500.0f};
        float thickness_{2600.0f};
        glm::vec3 color_{1.0f};
    };
}

#endif // YORK_ENGINE_ENVIRONMENT_INSTANCES_HXX
