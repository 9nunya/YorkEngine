#ifndef YORK_ENGINE_GRAPHICS_SERVICE_HXX
#define YORK_ENGINE_GRAPHICS_SERVICE_HXX

#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "engine/core/service.hxx"
#include "render/gpu_rating.hxx"
#include "render/render_frame.hxx"

namespace york::engine {
    class CameraInstance;

    // One rendered frame read back to the CPU: 8-bit RGBA, top row first,
    // alpha forced opaque.
    struct CameraCapture {
        std::uint32_t width{};
        std::uint32_t height{};
        std::vector<std::uint8_t> rgba;
    };

    // The player's quality choices, as opposed to what a scene authors. A
    // scene says "this place has bloom and depth of field"; these settings say
    // how much of that this machine and this player want, and how the frame is
    // rendered at all (resolution, anti-aliasing, shadows, vegetation).
    struct GraphicsSettings {
        // Which preset these values came from; Custom once any one differs.
        std::string preset{"High"};

        // ---- Anti-aliasing
        render::AntiAliasing antiAliasing{render::AntiAliasing::TAA};
        // TAA history kept per frame (0.8 lively .. 0.95 smooth) and the
        // sharpening that wins back what temporal accumulation softens.
        float taaFeedback{0.9f};
        float sharpness{0.3f};

        // ---- Resolution & geometry. renderScale 0 = automatic: every pixel of
        // the window, up to pixelBudget million of them, past which the scene
        // is drawn smaller and scaled up; otherwise 0.25..1.
        float renderScale{0.0f};
        float pixelBudget{2.1f};   // 0 = no limit
        // Shadow atlas edge in texels: 512..8192, 0 = renderer default.
        unsigned shadowResolution{2048};
        // The atlas all lamps share: 1024..8192.
        unsigned lampShadowResolution{4096};
        // Soft shadow edges, stone and brick relief, finer fog.
        bool softShadows{true};
        // How closely distant models follow their full detail (1 = authored).
        float modelDetail{1.0f};
        // Multipliers on how far trees keep their detail / how dense terrain is.
        float foliageDetail{0.3f};
        float terrainDetail{0.35f};

        // ---- Effects a scene may ask for. false = never, whatever the scene says.
        bool bloom{true};
        bool ambientOcclusion{true};
        bool reflections{true};
        bool sunRays{true};
        bool motionBlur{false};
        bool depthOfField{false};

        friend bool operator==(const GraphicsSettings &, const GraphicsSettings &) = default;
    };

    // Owns the player's GraphicsSettings and the named presets. Scripts change
    // it from the simulation thread; the Engine applies pending changes on the
    // render thread between frames (applying resolution or shadow size touches
    // the GPU), so a script call never stalls or races a frame in flight.
    class GraphicsService final : public Service {
    public:
        GraphicsService();

        // Preset names, lowest to highest: Low, Medium, High, Ultra. "Auto" is
        // accepted wherever a preset is, and means the one picked for this
        // machine (High until it has been measured).
        [[nodiscard]] static const std::vector<std::string> &presetNames();
        // The values of a named preset (case-insensitive); nullopt if unknown.
        [[nodiscard]] static std::optional<GraphicsSettings> presetSettings(std::string_view name);

        // The best preset this GPU should run smoothly in a window of `pixels`.
        // The most a GPU can run smoothly on a screen of `pixels`: a preset,
        // and how many million pixels it may render of them (0 = every one).
        // Fits the screen's refresh if it can: just missing it shows some
        // frames twice as long as others. Under 1280x720 only on the slowest chips.
        struct Pick {
            std::string preset;
            float pixelBudget{0.0f};
            // What Low may draw here, whether it was picked or chosen by hand.
            float lowBudget{0.95f};
        };
        [[nodiscard]] static Pick presetFor(const render::GpuRating &gpu, double pixels, int refreshHz = 0);
        // Remembers what "Auto" stands for.
        void setDetectedPreset(const Pick &pick);
        // Told of every frame: how long it took, and how much time the simulation
        // gave up in it because it could not keep up. The GPU's rating cannot know
        // of a laptop that slows its CPU down to feed the GPU. When the game keeps
        // running slower than life on "Auto", that comes to stand for a preset
        // less. Never raised again, and a preset someone chose is left alone.
        // True when it changed.
        bool notePace(double seconds, double dropped);
        // Told of every frame too: what the GPU took for it (0 = unknown), and how
        // many million pixels the window has. While Low takes the GPU longer than 50
        // frames a second allow, it draws fewer pixels, in at most two steps down to
        // half a million. The rating can promise more than a GPU keeps up once it is
        // warm or shares its power with the CPU. True when it changed.
        bool noteGpu(double seconds, double gpuMs, double windowMegapixels);

        // Replaces everything with a preset. False when the name is unknown.
        bool applyPreset(std::string_view name);
        // Replaces everything; the preset name becomes whichever preset
        // matches exactly, else "Custom".
        void setSettings(GraphicsSettings settings);
        [[nodiscard]] GraphicsSettings settings() const;

        // Single-setting edits (each marks the preset "Custom" if it differs
        // from the preset's own value). Return false for an out-of-range or
        // unknown value and change nothing.
        bool setAntiAliasing(std::string_view mode);   // "Off" | "FXAA" | "TAA"
        [[nodiscard]] static std::string_view antiAliasingName(render::AntiAliasing mode) noexcept;
        [[nodiscard]] static std::optional<render::AntiAliasing> parseAntiAliasing(std::string_view mode) noexcept;
        bool setRenderScale(float scale);
        bool setShadowResolution(unsigned texels);
        bool setFoliageDetail(float scale);
        bool setTerrainDetail(float scale);
        bool setTaaFeedback(float feedback);
        bool setSharpness(float amount);
        // "Bloom", "AmbientOcclusion", "Reflections", "SunRays", "MotionBlur", "DepthOfField".
        bool setEffect(std::string_view name, bool enabled);
        [[nodiscard]] std::optional<bool> effect(std::string_view name) const;

        // Engine side: true once if settings changed since the last call.
        [[nodiscard]] bool consumeChange(GraphicsSettings &out);
        // Narrows what a scene authored down to what the player allows.
        void constrain(render::PostProcessSettings &post) const;

        // ---- Captures (game.Graphics:Capture / Screenshot) ----------------
        // Renders the World from `camera` (null = the current camera) into a
        // width x height image (0 = the window's size) and reads it back. The
        // Engine installs the handler; it throws on a headless Engine.
        using CaptureHandler = std::function<CameraCapture(const CameraInstance *camera, std::uint32_t width,
                                                           std::uint32_t height, bool includeUi)>;
        void setCaptureHandler(CaptureHandler handler);
        [[nodiscard]] CameraCapture capture(const CameraInstance *camera, std::uint32_t width, std::uint32_t height,
                                            bool includeUi) const;
        // Where Image:Save and Screenshot write: relative paths only, kept
        // inside this directory (the project folder; `york test` points it
        // at the test output folder). Empty disables saving.
        void setCaptureDirectory(std::filesystem::path directory);
        [[nodiscard]] std::filesystem::path captureDirectory() const;
        // `path` resolved under the capture directory, parent folders
        // created. Throws for an absolute path, '..', or no directory.
        [[nodiscard]] std::filesystem::path resolveCapturePath(std::string_view path) const;

    private:
        void commit(GraphicsSettings next);

        mutable std::mutex mutex_;
        CaptureHandler captureHandler_;
        std::filesystem::path captureDirectory_;
        GraphicsSettings settings_;
        Pick detected_{"High", 2.1f};
        // notePace: the stretch being watched (s), what was dropped in it, and how many in a row were bad.
        double paceTime_{0.0}, paceDropped_{0.0};
        int slowStretches_{0};
        // noteGpu: the same.
        double gpuSeconds_{0.0}, gpuTotalMs_{0.0};
        int gpuFrames_{0}, gpuSlowStretches_{0};
        bool automatic_{false};   // the settings are "Auto"'s, not someone's choice
        bool dirty_{true};   // the first frame applies the initial values
    };
}

#endif // YORK_ENGINE_GRAPHICS_SERVICE_HXX
