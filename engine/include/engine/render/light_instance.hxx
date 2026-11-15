#ifndef YORK_ENGINE_LIGHT_INSTANCE_HXX
#define YORK_ENGINE_LIGHT_INSTANCE_HXX

#include <string>

#include "engine/core/positional_instance.hxx"
#include "types/light.hxx"

namespace york::engine {
    class LightInstance final : public PositionalInstance {
    public:
        explicit LightInstance(types::Light light = {}, std::string name = "Light");

        [[nodiscard]] const types::Light &light() const noexcept { return light_; }
        [[nodiscard]] types::Light worldLight() const;
        void setLight(types::Light light);

        Event<> LightChanged;

    private:
        types::Light light_;
    };
}

#endif // YORK_ENGINE_LIGHT_INSTANCE_HXX
