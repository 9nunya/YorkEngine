#include "engine/render/light_instance.hxx"

#include <utility>

namespace york::engine {
    LightInstance::LightInstance(types::Light light, std::string name)
        : PositionalInstance{{}, InstanceType::Light, std::move(name)},
          light_{std::move(light)} {}

    types::Light LightInstance::worldLight() const {
        types::Light result = light_;
        const PFrame world = worldPFrame();
        result.position = world.position;
        result.directionToLight = glm::normalize(world.rotation * result.directionToLight);
        result.spotDirection = glm::normalize(world.rotation * result.spotDirection);
        return result;
    }

    void LightInstance::setLight(types::Light light) {
        light_ = std::move(light);
        LightChanged.fire();
    }
}
