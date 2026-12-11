#ifndef YORK_WORLD_HXX
#define YORK_WORLD_HXX

#include <cmath>
#include <stdexcept>

#include <glm/glm.hpp>

#include "engine/core/instance.hxx"

namespace york::engine {
    class MaterialLibrary;

    // The single authoritative Instance tree owned by Engine.
    class World final : public Instance {
    public:
        World() : Instance{{}, InstanceType::World, "World"} {}

        // The engine's built-in material directory (part.Material = "Wood").
        // Set by Engine once the catalog is uploaded; null before that or in a
        // headless World with no renderer.
        [[nodiscard]] const MaterialLibrary *materialLibrary() const noexcept { return materialLibrary_; }
        void setMaterialLibrary(const MaterialLibrary *library) noexcept { materialLibrary_ = library; }

        // Air movement in m/s: drifts clouds and particles and sways
        // foliage that is set to move in the wind.
        [[nodiscard]] const glm::vec3 &globalWind() const noexcept { return globalWind_; }
        void setGlobalWind(const glm::vec3 wind) {
            if (!std::isfinite(wind.x) || !std::isfinite(wind.y) || !std::isfinite(wind.z))
                throw std::invalid_argument("GlobalWind must be finite");
            globalWind_ = wind;
        }

    private:
        glm::vec3 globalWind_{0.0f};
        const MaterialLibrary *materialLibrary_{nullptr};
    };
}

#endif // YORK_WORLD_HXX
