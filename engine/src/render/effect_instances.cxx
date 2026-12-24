#include "engine/render/effect_instances.hxx"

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
    }

    PostEffectInstance::PostEffectInstance(std::string name) : Instance{{}, InstanceType::Nothing, std::move(name)} {}

    BloomEffectInstance::BloomEffectInstance(std::string name) : PostEffectInstance{std::move(name)} {}
    void BloomEffectInstance::setIntensity(const float value) { intensity_ = checked(value, 0.0f, 1.0f, "Intensity"); }
    void BloomEffectInstance::setSize(const float value) { size_ = checked(value, 0.0f, 1.0f, "Size"); }
    void BloomEffectInstance::apply(render::PostProcessSettings &settings) const {
        settings.bloomIntensity = intensity_;
        settings.bloomRadius = 0.001f + size_ * 0.01f;
    }

    ExposureEffectInstance::ExposureEffectInstance(std::string name) : PostEffectInstance{std::move(name)} {}
    void ExposureEffectInstance::setCompensation(const float stops) { compensation_ = checked(stops, -10.0f, 10.0f, "Compensation"); }
    void ExposureEffectInstance::setAdaptationSpeed(const float value) { adaptationSpeed_ = checked(value, 0.0f, 100.0f, "AdaptationSpeed"); }
    void ExposureEffectInstance::apply(render::PostProcessSettings &settings) const {
        settings.autoExposure = autoExposure_;
        settings.exposureCompensation = compensation_;
        settings.adaptationRate = adaptationSpeed_;
    }

    SunRaysEffectInstance::SunRaysEffectInstance(std::string name) : PostEffectInstance{std::move(name)} {}
    void SunRaysEffectInstance::setIntensity(const float value) { intensity_ = checked(value, 0.0f, 10.0f, "Intensity"); }
    void SunRaysEffectInstance::setSpread(const float value) { spread_ = checked(value, 0.0f, 1.0f, "Spread"); }
    void SunRaysEffectInstance::apply(render::PostProcessSettings &settings) const {
        settings.sunRays = intensity_;
        settings.sunRayLength = spread_;
    }

    DepthOfFieldEffectInstance::DepthOfFieldEffectInstance(std::string name) : PostEffectInstance{std::move(name)} {}
    void DepthOfFieldEffectInstance::setFocusDistance(const float metres) { focusDistance_ = checked(metres, 0.01f, 100000.0f, "FocusDistance"); }
    void DepthOfFieldEffectInstance::setInFocusRadius(const float metres) { inFocusRadius_ = checked(metres, 0.0f, 100000.0f, "InFocusRadius"); }
    void DepthOfFieldEffectInstance::setNearIntensity(const float value) { nearIntensity_ = checked(value, 0.0f, 1.0f, "NearIntensity"); }
    void DepthOfFieldEffectInstance::setFarIntensity(const float value) { farIntensity_ = checked(value, 0.0f, 1.0f, "FarIntensity"); }
    void DepthOfFieldEffectInstance::setMaxBlur(const float value) { maxBlur_ = checked(value, 0.0f, 0.05f, "MaxBlur"); }
    void DepthOfFieldEffectInstance::apply(render::PostProcessSettings &settings) const {
        settings.autoFocus = autoFocus_;
        settings.focusDistance = focusDistance_;
        settings.inFocusRadius = inFocusRadius_;
        settings.nearBlur = nearIntensity_;
        settings.farBlur = farIntensity_;
        settings.maxBlur = maxBlur_;
    }

    AmbientOcclusionEffectInstance::AmbientOcclusionEffectInstance(std::string name) : PostEffectInstance{std::move(name)} {}
    void AmbientOcclusionEffectInstance::setIntensity(const float value) { intensity_ = checked(value, 0.0f, 2.0f, "Intensity"); }
    void AmbientOcclusionEffectInstance::setRadius(const float metres) { radius_ = checked(metres, 0.05f, 10.0f, "Radius"); }
    void AmbientOcclusionEffectInstance::apply(render::PostProcessSettings &settings) const {
        settings.ambientOcclusion = intensity_;
        settings.aoRadius = radius_;
    }

    MotionBlurEffectInstance::MotionBlurEffectInstance(std::string name) : PostEffectInstance{std::move(name)} {}
    void MotionBlurEffectInstance::setShutter(const float value) { shutter_ = checked(value, 0.0f, 1.0f, "Shutter"); }
    void MotionBlurEffectInstance::apply(render::PostProcessSettings &settings) const { settings.motionBlur = shutter_; }

    FilmEffectInstance::FilmEffectInstance(std::string name) : PostEffectInstance{std::move(name)} {}
    void FilmEffectInstance::setStrength(const float value) { strength_ = checked(value, 0.0f, 1.0f, "Strength"); }
    void FilmEffectInstance::setContrast(const float value) { contrast_ = checked(value, 0.5f, 2.0f, "Contrast"); }
    void FilmEffectInstance::setSaturation(const float value) { saturation_ = checked(value, 0.0f, 2.0f, "Saturation"); }
    void FilmEffectInstance::setWarmth(const float value) { warmth_ = checked(value, -1.0f, 1.0f, "Warmth"); }
    void FilmEffectInstance::setGrain(const float value) { grain_ = checked(value, 0.0f, 1.0f, "Grain"); }
    void FilmEffectInstance::apply(render::PostProcessSettings &settings) const {
        settings.filmStrength = strength_;
        settings.filmContrast = contrast_;
        settings.filmSaturation = saturation_;
        settings.filmWarmth = warmth_;
        settings.filmGrain = grain_;
    }
}
