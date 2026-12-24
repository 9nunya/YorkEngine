#ifndef YORK_ENGINE_EFFECT_INSTANCES_HXX
#define YORK_ENGINE_EFFECT_INSTANCES_HXX

#include <string>

#include "engine/core/instance.hxx"
#include "render/render_frame.hxx"

namespace york::engine {
    // Camera post effects. Anywhere in the World; the first enabled one of
    // each class applies to every frame.
    class PostEffectInstance : public Instance {
    public:
        [[nodiscard]] bool enabled() const noexcept { return enabled_; }
        void setEnabled(bool enabled) { enabled_ = enabled; }
        // Writes this effect into the frame's settings.
        virtual void apply(render::PostProcessSettings &settings) const = 0;

    protected:
        explicit PostEffectInstance(std::string name);

    private:
        bool enabled_{true};
    };

    // Glow around bright light.
    class BloomEffectInstance final : public PostEffectInstance {
    public:
        explicit BloomEffectInstance(std::string name = "Bloom");
        // 0..1 of the image that is glow.
        [[nodiscard]] float intensity() const noexcept { return intensity_; }
        void setIntensity(float value);
        // How wide the glow spreads, 0..1.
        [[nodiscard]] float size() const noexcept { return size_; }
        void setSize(float value);
        void apply(render::PostProcessSettings &settings) const override;

    private:
        float intensity_{0.05f};
        float size_{0.35f};
    };

    // Exposure that adapts like an eye: bright skies darken, shade opens up.
    class ExposureEffectInstance final : public PostEffectInstance {
    public:
        explicit ExposureEffectInstance(std::string name = "Exposure");
        [[nodiscard]] bool autoExposure() const noexcept { return autoExposure_; }
        void setAutoExposure(bool value) { autoExposure_ = value; }
        // Stops added on top (+1 doubles brightness).
        [[nodiscard]] float compensation() const noexcept { return compensation_; }
        void setCompensation(float stops);
        // Per second: how quickly it adapts.
        [[nodiscard]] float adaptationSpeed() const noexcept { return adaptationSpeed_; }
        void setAdaptationSpeed(float value);
        void apply(render::PostProcessSettings &settings) const override;

    private:
        bool autoExposure_{true};
        float compensation_{0.0f};
        float adaptationSpeed_{1.5f};
    };

    // Shafts of sunlight through gaps in leaves, grass and clouds.
    class SunRaysEffectInstance final : public PostEffectInstance {
    public:
        explicit SunRaysEffectInstance(std::string name = "SunRays");
        [[nodiscard]] float intensity() const noexcept { return intensity_; }
        void setIntensity(float value);
        // 0..1: how far across the screen the shafts reach.
        [[nodiscard]] float spread() const noexcept { return spread_; }
        void setSpread(float value);
        void apply(render::PostProcessSettings &settings) const override;

    private:
        float intensity_{0.35f};
        float spread_{0.65f};
    };

    // Lens focus: sharp around FocusDistance, blurred in front and behind.
    // FarIntensity alone softens a whole distant landscape.
    class DepthOfFieldEffectInstance final : public PostEffectInstance {
    public:
        explicit DepthOfFieldEffectInstance(std::string name = "DepthOfField");
        // Focus on what the centre of the screen shows, easing like a
        // camera's autofocus; FocusDistance is then ignored.
        [[nodiscard]] bool autoFocus() const noexcept { return autoFocus_; }
        void setAutoFocus(bool value) { autoFocus_ = value; }
        [[nodiscard]] float focusDistance() const noexcept { return focusDistance_; }
        void setFocusDistance(float metres);
        [[nodiscard]] float inFocusRadius() const noexcept { return inFocusRadius_; }
        void setInFocusRadius(float metres);
        [[nodiscard]] float nearIntensity() const noexcept { return nearIntensity_; }
        void setNearIntensity(float value);
        [[nodiscard]] float farIntensity() const noexcept { return farIntensity_; }
        void setFarIntensity(float value);
        // Largest blur, as a fraction of the screen height (0..0.05).
        [[nodiscard]] float maxBlur() const noexcept { return maxBlur_; }
        void setMaxBlur(float value);
        void apply(render::PostProcessSettings &settings) const override;

    private:
        bool autoFocus_{false};
        float focusDistance_{12.0f};
        float inFocusRadius_{6.0f};
        float nearIntensity_{0.6f};
        float farIntensity_{0.35f};
        float maxBlur_{0.01f};
    };

    // Nearby geometry darkening the sky light: creases, the base of grass
    // and trunks, under ledges.
    class AmbientOcclusionEffectInstance final : public PostEffectInstance {
    public:
        explicit AmbientOcclusionEffectInstance(std::string name = "AmbientOcclusion");
        // 0..2: how dark fully enclosed places get.
        [[nodiscard]] float intensity() const noexcept { return intensity_; }
        void setIntensity(float value);
        // Metres: how far around a point is searched for occluders.
        [[nodiscard]] float radius() const noexcept { return radius_; }
        void setRadius(float metres);
        void apply(render::PostProcessSettings &settings) const override;

    private:
        float intensity_{1.0f};
        float radius_{1.2f};
    };

    // Camera motion blur.
    class MotionBlurEffectInstance final : public PostEffectInstance {
    public:
        explicit MotionBlurEffectInstance(std::string name = "MotionBlur");
        // The shutter as a fraction of the frame: 0.5 is a film camera's
        // 180 degrees.
        [[nodiscard]] float shutter() const noexcept { return shutter_; }
        void setShutter(float value);
        void apply(render::PostProcessSettings &settings) const override;

    private:
        float shutter_{0.5f};
    };

    // The look of film: highlights that roll off to white instead of
    // clipping in colour, a grade, and grain.
    class FilmEffectInstance final : public PostEffectInstance {
    public:
        explicit FilmEffectInstance(std::string name = "Film");
        // 0..1: how much of the film curve and grade replaces the plain one.
        [[nodiscard]] float strength() const noexcept { return strength_; }
        void setStrength(float value);
        [[nodiscard]] float contrast() const noexcept { return contrast_; }
        void setContrast(float value);
        [[nodiscard]] float saturation() const noexcept { return saturation_; }
        void setSaturation(float value);
        // -1..1: cold to warm lights, against the opposite in the shadows.
        [[nodiscard]] float warmth() const noexcept { return warmth_; }
        void setWarmth(float value);
        [[nodiscard]] float grain() const noexcept { return grain_; }
        void setGrain(float value);
        void apply(render::PostProcessSettings &settings) const override;

    private:
        float strength_{1.0f};
        float contrast_{1.1f};
        float saturation_{1.1f};
        float warmth_{0.0f};
        float grain_{0.25f};
    };
}

#endif // YORK_ENGINE_EFFECT_INSTANCES_HXX
