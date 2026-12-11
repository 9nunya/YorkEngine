#ifndef YORK_ENGINE_VIGNETTE_INSTANCE_HXX
#define YORK_ENGINE_VIGNETTE_INSTANCE_HXX

#include <string>

#include <glm/glm.hpp>

#include "engine/core/instance.hxx"
#include "render/render_frame.hxx"

namespace york::engine {
    // A screen vignette: anywhere in the World it darkens, tints and blurs
    // the edges of the view, drawn over the finished scene. Several stack in
    // the order they were added.
    //
    //   Intensity  0..1  how far the edge is tinted toward Color
    //   Color            the tint (black darkens, red is a hurt flash)
    //   Radius     0..1  where it starts: 0 the centre, 1 the corners
    //   Softness   0..1  how far past Radius it takes to reach full
    //   Blur       0..1  how far the edge is blurred
    //   Enabled
    class VignetteInstance final : public Instance {
    public:
        explicit VignetteInstance(std::string name = "Vignette");

        [[nodiscard]] const render::ScreenVignette &vignette() const noexcept { return vignette_; }
        [[nodiscard]] bool enabled() const noexcept { return enabled_; }

        // Setters reject non-finite or out-of-range values with std::invalid_argument.
        void setIntensity(float intensity);
        void setColor(glm::vec3 color);
        void setRadius(float radius);
        void setSoftness(float softness);
        void setBlur(float blur);
        void setEnabled(bool enabled);

        Event<> VignetteChanged;

    private:
        render::ScreenVignette vignette_{};
        bool enabled_{true};
    };
}

#endif // YORK_ENGINE_VIGNETTE_INSTANCE_HXX
