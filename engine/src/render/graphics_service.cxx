#include "engine/render/graphics_service.hxx"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <stdexcept>
#include <string>

namespace york::engine {
    namespace {
        std::string lower(const std::string_view text) {
            std::string result{text};
            std::ranges::transform(result, result.begin(), [](const unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            return result;
        }

        GraphicsSettings make(const char *name, const render::AntiAliasing aa, const float renderScale,
                              const unsigned shadows, const float foliage, const float terrain,
                              const bool ao, const bool reflections, const bool rays, const bool bloom) {
            GraphicsSettings s;
            s.preset = name;
            s.antiAliasing = aa;
            s.renderScale = renderScale;
            s.shadowResolution = shadows;
            s.foliageDetail = foliage;
            s.terrainDetail = terrain;
            s.ambientOcclusion = ao;
            s.reflections = reflections;
            s.sunRays = rays;
            s.bloom = bloom;
            s.motionBlur = false;
            s.depthOfField = true;
            return s;
        }

        const std::vector<GraphicsSettings> &presets() {
            using AA = render::AntiAliasing;
            static const std::vector<GraphicsSettings> list = [] {
                std::vector<GraphicsSettings> p;
                //                name      AA        scale shadow foliage terrain  AO     refl   rays   bloom
                p.push_back(make("Low",    AA::FXAA, 0.0f, 1024, 0.15f, 0.2f,  false, false, false, false));
                p.back().pixelBudget = 0.95f;   // 1280x720
                p.back().lampShadowResolution = 2048;
                p.back().modelDetail = 0.4f;
                p.back().softShadows = false;
                p.back().depthOfField = false;
                p.push_back(make("Medium", AA::TAA,  0.0f, 2048, 0.25f, 0.3f,  true,  false, false, true));
                p.back().pixelBudget = 1.45f;   // 1600x900
                p.back().lampShadowResolution = 2048;
                p.back().modelDetail = 0.7f;
                p.push_back(make("High",   AA::TAA,  0.0f, 2048, 0.3f,  0.35f, true,  true,  true,  true));
                p.back().pixelBudget = 2.1f;    // 1920x1080
                // Blurs what moves, not only the view, so a fast hand reads as fast.
                p.back().motionBlur = true;
                GraphicsSettings ultra = make("Ultra", AA::TAA, 0.0f, 4096, 1.0f, 1.0f, true, true, true, true);
                ultra.pixelBudget = 0.0f;
                ultra.modelDetail = 1.5f;
                ultra.taaFeedback = 0.92f;
                ultra.motionBlur = true;
                p.push_back(ultra);
                return p;
            }();
            return list;
        }

        // The preset these values match exactly, else "Custom".
        std::string nameFor(GraphicsSettings settings) {
            for (const GraphicsSettings &preset : presets()) {
                settings.preset = preset.preset;
                // Auto fits this to the machine.
                settings.pixelBudget = preset.pixelBudget;
                if (settings == preset)
                    return preset.preset;
            }
            return "Custom";
        }
    }

    GraphicsService::GraphicsService() : Service{"GraphicsService"}, settings_{*presetSettings("High")} {}

    const std::vector<std::string> &GraphicsService::presetNames() {
        static const std::vector<std::string> names = [] {
            std::vector<std::string> result;
            for (const GraphicsSettings &preset : presets())
                result.push_back(preset.preset);
            return result;
        }();
        return names;
    }

    std::optional<GraphicsSettings> GraphicsService::presetSettings(const std::string_view name) {
        const std::string wanted = lower(name);
        for (const GraphicsSettings &preset : presets())
            if (lower(preset.preset) == wanted)
                return preset;
        return std::nullopt;
    }

    void GraphicsService::commit(GraphicsSettings next) {
        next.preset = nameFor(next);
        const std::scoped_lock lock{mutex_};
        automatic_ = false;
        if (next == settings_)
            return;
        settings_ = std::move(next);
        dirty_ = true;
    }

    bool GraphicsService::applyPreset(const std::string_view name) {
        if (lower(name) != "auto") {
            auto preset = presetSettings(name);
            if (preset && preset->preset == "Low") {
                const std::scoped_lock lock{mutex_};
                preset->pixelBudget = std::min(preset->pixelBudget, detected_.lowBudget);
            }
            if (preset)
                commit(*preset);
            return preset.has_value();
        }
        Pick pick;
        {
            const std::scoped_lock lock{mutex_};
            pick = detected_;
        }
        GraphicsSettings settings = *presetSettings(pick.preset);
        settings.pixelBudget = pick.pixelBudget;
        commit(std::move(settings));
        const std::scoped_lock lock{mutex_};
        automatic_ = true;
        return true;
    }

    bool GraphicsService::notePace(const double seconds, const double dropped) {
        constexpr double kStretch = 3.0, kTolerated = 0.15, kHitch = 0.5;
        if (seconds > kHitch) {   // loading, or the window was dragged: says nothing of the pace
            paceTime_ = paceDropped_ = 0.0;
            return false;
        }
        paceTime_ += seconds;
        paceDropped_ += dropped;
        if (paceTime_ < kStretch)
            return false;
        slowStretches_ = paceDropped_ > kTolerated * paceTime_ ? slowStretches_ + 1 : 0;
        paceTime_ = paceDropped_ = 0.0;
        if (slowStretches_ < 3)   // a short slowdown can fall into two
            return false;
        slowStretches_ = 0;
        {
            const std::scoped_lock lock{mutex_};
            const auto &names = presetNames();
            const auto at = std::find(names.begin(), names.end(), detected_.preset);
            if (!automatic_ || at == names.begin() || at == names.end())
                return false;
            detected_.preset = *std::prev(at);
            const float most = detected_.preset == "Low" ? detected_.lowBudget
                                                         : presetSettings(detected_.preset)->pixelBudget;
            detected_.pixelBudget = detected_.pixelBudget > 0.0f ? std::min(detected_.pixelBudget, most) : most;
        }
        applyPreset("Auto");
        return true;
    }

    bool GraphicsService::noteGpu(const double seconds, const double gpuMs, const double windowMegapixels) {
        constexpr double kStretch = 3.0, kMostMs = 20.0, kHitch = 0.5;
        const auto restart = [this] {
            gpuSeconds_ = gpuTotalMs_ = 0.0;
            gpuFrames_ = 0;
        };
        const std::scoped_lock lock{mutex_};
        // Only Low gives way, and not a scale of its own that was asked for on
        // purpose. What another preset took says nothing about Low.
        if (settings_.preset != "Low" || settings_.renderScale > 0.0f || settings_.pixelBudget <= 0.0f) {
            restart();
            gpuSlowStretches_ = 0;
            return false;
        }
        if (seconds > kHitch) {
            restart();
            return false;
        }
        if (gpuMs <= 0.0)
            return false;
        gpuSeconds_ += seconds;
        gpuTotalMs_ += gpuMs;
        ++gpuFrames_;
        if (gpuSeconds_ < kStretch)
            return false;
        gpuSlowStretches_ = gpuTotalMs_ > kMostMs * gpuFrames_ ? gpuSlowStretches_ + 1 : 0;
        restart();
        if (gpuSlowStretches_ < 2)
            return false;
        gpuSlowStretches_ = 0;
        const double drawn = std::min(static_cast<double>(settings_.pixelBudget), windowMegapixels);
        const float next = drawn > 0.75 ? 0.7f : 0.5f;
        if (drawn < next + 0.05)
            return false;
        settings_.pixelBudget = detected_.lowBudget = next;
        if (detected_.preset == "Low")
            detected_.pixelBudget = next;
        dirty_ = true;
        return true;
    }

    void GraphicsService::setDetectedPreset(const Pick &pick) {
        if (const auto preset = presetSettings(pick.preset)) {
            const std::scoped_lock lock{mutex_};
            detected_ = {preset->preset, pick.pixelBudget, pick.lowBudget};
        }
    }

    GraphicsService::Pick GraphicsService::presetFor(const render::GpuRating &gpu, const double pixels,
                                                      const int refreshHz) {
        // A little over 1280x720, so rounding never scales that.
        constexpr double kFewest = 0.95;
        const double screen = pixels * 1.0e-6;
        if (gpu.passMs <= 0.0)
            return gpu.integrated && !gpu.tiled ? Pick{"Low", static_cast<float>(kFewest)} : Pick{"High", 2.1f};
        // What a hard frame (an alley at night, wet, eight lamps) takes with
        // each preset on an M1 Pro: a part that does not grow with the picture,
        // and one per million pixels rendered. Another GPU takes as many times
        // longer as it did for the rating pass; one that shades covered
        // surfaces too (anything but Apple's) about a third more on top.
        constexpr double kReferencePassMs = 0.44;
        constexpr double kOutputMs = 0.3;   // per million pixels of the screen
        // `fewest`: with less than this, the next preset down looks better.
        struct Cost { const char *name; double fixedMs, perMegapixelMs, mostMs, fewest; };
        constexpr std::array costs{Cost{"Ultra", 2.0, 9.0, 8.0, 2.0}, Cost{"High", 1.5, 6.3, 100.0, 1.25},
                                   Cost{"Medium", 1.2, 4.8, 100.0, kFewest}};
        // Under 3 GB of its own a card runs out before it runs slow.
        const bool small = !gpu.integrated && gpu.memory < 3'000'000'000ull;
        const double slower = gpu.passMs / kReferencePassMs * (gpu.tiled ? 1.0 : 1.35);
        // Every refresh of the screen with a little to spare, else 80 a second.
        const double everyRefresh = 920.0 / std::max(refreshHz > 0 ? refreshHz : 80, 60);
        // Low shades little, and on the slowest chips even that is too much at
        // 1280x720: they draw fewer pixels, never under half a million. Measured
        // on a UHD 630 (4.6 ms rating): 36 ms at 0.9 million, 24 at 0.4.
        const auto low = static_cast<float>(
            std::clamp((13.0 / slower - 0.4 - kOutputMs * screen) / 1.75, 0.5, kFewest));
        for (const double wantedMs : {everyRefresh, 12.5})
            for (const Cost &cost : costs) {
                if (small && std::string_view{cost.name} != "Medium")
                    continue;
                const double affords = (std::min(wantedMs, cost.mostMs) / slower - cost.fixedMs - kOutputMs * screen) /
                                       cost.perMegapixelMs;
                if (affords >= screen)
                    return {cost.name, 0.0f, low};
                if (affords >= cost.fewest)
                    return {cost.name, static_cast<float>(affords), low};
            }
        return {"Low", low, low};
    }

    void GraphicsService::setSettings(GraphicsSettings settings) {
        settings.pixelBudget = settings.pixelBudget <= 0.0f ? 0.0f : std::clamp(settings.pixelBudget, 0.2f, 50.0f);
        settings.lampShadowResolution = std::clamp(settings.lampShadowResolution, 1024u, 8192u);
        settings.modelDetail = std::clamp(settings.modelDetail, 0.1f, 4.0f);
        settings.renderScale = settings.renderScale <= 0.0f ? 0.0f : std::clamp(settings.renderScale, 0.25f, 1.0f);
        settings.shadowResolution = settings.shadowResolution == 0 ? 0 : std::clamp(settings.shadowResolution, 512u, 8192u);
        settings.foliageDetail = std::clamp(settings.foliageDetail, 0.1f, 1.0f);
        settings.terrainDetail = std::clamp(settings.terrainDetail, 0.1f, 1.0f);
        settings.taaFeedback = std::clamp(settings.taaFeedback, 0.0f, 0.97f);
        settings.sharpness = std::clamp(settings.sharpness, 0.0f, 1.0f);
        commit(std::move(settings));
    }

    GraphicsSettings GraphicsService::settings() const {
        const std::scoped_lock lock{mutex_};
        return settings_;
    }

    std::string_view GraphicsService::antiAliasingName(const render::AntiAliasing mode) noexcept {
        switch (mode) {
            case render::AntiAliasing::None: return "Off";
            case render::AntiAliasing::FXAA: return "FXAA";
            case render::AntiAliasing::TAA: return "TAA";
        }
        return "Off";
    }

    std::optional<render::AntiAliasing> GraphicsService::parseAntiAliasing(const std::string_view mode) noexcept {
        const std::string word = lower(mode);
        if (word == "off" || word == "none") return render::AntiAliasing::None;
        if (word == "fxaa") return render::AntiAliasing::FXAA;
        if (word == "taa") return render::AntiAliasing::TAA;
        return std::nullopt;
    }

    bool GraphicsService::setAntiAliasing(const std::string_view mode) {
        const auto parsed = parseAntiAliasing(mode);
        if (!parsed)
            return false;
        GraphicsSettings next = settings();
        next.antiAliasing = *parsed;
        commit(std::move(next));
        return true;
    }

    bool GraphicsService::setRenderScale(const float scale) {
        if (!std::isfinite(scale) || scale < 0.0f || scale > 1.0f || (scale > 0.0f && scale < 0.25f))
            return false;
        GraphicsSettings next = settings();
        next.renderScale = scale;
        commit(std::move(next));
        return true;
    }

    bool GraphicsService::setShadowResolution(const unsigned texels) {
        if (texels != 0 && (texels < 512 || texels > 8192))
            return false;
        GraphicsSettings next = settings();
        next.shadowResolution = texels;
        commit(std::move(next));
        return true;
    }

    bool GraphicsService::setFoliageDetail(const float scale) {
        if (!std::isfinite(scale) || scale < 0.1f || scale > 1.0f)
            return false;
        GraphicsSettings next = settings();
        next.foliageDetail = scale;
        commit(std::move(next));
        return true;
    }

    bool GraphicsService::setTerrainDetail(const float scale) {
        if (!std::isfinite(scale) || scale < 0.1f || scale > 1.0f)
            return false;
        GraphicsSettings next = settings();
        next.terrainDetail = scale;
        commit(std::move(next));
        return true;
    }

    bool GraphicsService::setTaaFeedback(const float feedback) {
        if (!std::isfinite(feedback) || feedback < 0.0f || feedback > 0.97f)
            return false;
        GraphicsSettings next = settings();
        next.taaFeedback = feedback;
        commit(std::move(next));
        return true;
    }

    bool GraphicsService::setSharpness(const float amount) {
        if (!std::isfinite(amount) || amount < 0.0f || amount > 1.0f)
            return false;
        GraphicsSettings next = settings();
        next.sharpness = amount;
        commit(std::move(next));
        return true;
    }

    namespace {
        bool *effectField(GraphicsSettings &s, const std::string &name) {
            if (name == "bloom") return &s.bloom;
            if (name == "ambientocclusion" || name == "ao") return &s.ambientOcclusion;
            if (name == "reflections") return &s.reflections;
            if (name == "sunrays") return &s.sunRays;
            if (name == "motionblur") return &s.motionBlur;
            if (name == "softshadows") return &s.softShadows;
            if (name == "depthoffield" || name == "dof") return &s.depthOfField;
            return nullptr;
        }
    }

    bool GraphicsService::setEffect(const std::string_view name, const bool enabled) {
        GraphicsSettings next = settings();
        bool *field = effectField(next, lower(name));
        if (field == nullptr)
            return false;
        *field = enabled;
        commit(std::move(next));
        return true;
    }

    std::optional<bool> GraphicsService::effect(const std::string_view name) const {
        GraphicsSettings copy = settings();
        const bool *field = effectField(copy, lower(name));
        return field != nullptr ? std::optional<bool>{*field} : std::nullopt;
    }

    bool GraphicsService::consumeChange(GraphicsSettings &out) {
        const std::scoped_lock lock{mutex_};
        if (!dirty_)
            return false;
        dirty_ = false;
        out = settings_;
        return true;
    }

    void GraphicsService::constrain(render::PostProcessSettings &post) const {
        const GraphicsSettings s = settings();
        if (!s.bloom) post.bloomIntensity = 0.0f;
        if (!s.ambientOcclusion) post.ambientOcclusion = 0.0f;
        if (!s.reflections) post.reflections = 0.0f;
        if (!s.sunRays) post.sunRays = 0.0f;
        if (!s.motionBlur) post.motionBlur = 0.0f;
        if (!s.depthOfField) { post.nearBlur = 0.0f; post.farBlur = 0.0f; }
        post.antiAliasing = s.antiAliasing;
        post.taaFeedback = s.taaFeedback;
        post.aaSharpness = s.sharpness;
    }

    void GraphicsService::setCaptureHandler(CaptureHandler handler) {
        const std::scoped_lock lock{mutex_};
        captureHandler_ = std::move(handler);
    }

    CameraCapture GraphicsService::capture(const CameraInstance *camera, const std::uint32_t width,
                                           const std::uint32_t height, const bool includeUi) const {
        CaptureHandler handler;
        {
            const std::scoped_lock lock{mutex_};
            handler = captureHandler_;
        }
        if (!handler)
            throw std::runtime_error("this engine cannot render captures (it has no renderer)");
        // Called without the lock: the handler may wait on the main thread.
        return handler(camera, width, height, includeUi);
    }

    void GraphicsService::setCaptureDirectory(std::filesystem::path directory) {
        const std::scoped_lock lock{mutex_};
        captureDirectory_ = std::move(directory);
    }

    std::filesystem::path GraphicsService::captureDirectory() const {
        const std::scoped_lock lock{mutex_};
        return captureDirectory_;
    }

    std::filesystem::path GraphicsService::resolveCapturePath(const std::string_view path) const {
        namespace fs = std::filesystem;
        const fs::path root = captureDirectory();
        if (root.empty())
            throw std::runtime_error("captures cannot be saved: this game has no project folder to write into");
        const fs::path relative{std::string{path}};
        if (path.empty() || relative.is_absolute() || relative.has_root_name() || relative.has_root_directory())
            throw std::runtime_error("capture path must be relative to the project folder: " + std::string{path});
        for (const fs::path &part : relative)
            if (part == "..")
                throw std::runtime_error("capture path may not leave the project folder: " + std::string{path});
        fs::path target = root / relative;
        if (target.extension().empty())
            target += ".png";
        std::error_code error;
        fs::create_directories(target.parent_path(), error);
        if (error)
            throw std::runtime_error("cannot create " + target.parent_path().string() + ": " + error.message());
        return target;
    }
}
