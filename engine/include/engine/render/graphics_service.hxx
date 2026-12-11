#ifndef YORK_ENGINE_GRAPHICS_SERVICE_HXX
#define YORK_ENGINE_GRAPHICS_SERVICE_HXX

#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "engine/core/service.hxx"
#include "render/render_frame.hxx"

namespace york::engine {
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

        // ---- Resolution & geometry. renderScale 0 = automatic (the engine
        // picks ~one rendered pixel per window point); otherwise 0.25..1.
        float renderScale{0.0f};
        // Shadow atlas edge in texels: 512..8192, 0 = renderer default.
        unsigned shadowResolution{2048};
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

        // Preset names, lowest to highest: Low, Medium, High, Ultra.
        [[nodiscard]] static const std::vector<std::string> &presetNames();
        // The values of a named preset (case-insensitive); nullopt if unknown.
        [[nodiscard]] static std::optional<GraphicsSettings> presetSettings(std::string_view name);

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

    private:
        void commit(GraphicsSettings next);

        mutable std::mutex mutex_;
        GraphicsSettings settings_;
        bool dirty_{true};   // the first frame applies the initial values
    };
}

#endif // YORK_ENGINE_GRAPHICS_SERVICE_HXX
