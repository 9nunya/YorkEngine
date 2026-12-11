#ifndef YORK_ENGINE_POSITIONAL_INSTANCE_HXX
#define YORK_ENGINE_POSITIONAL_INSTANCE_HXX

#include "engine/core/instance.hxx"
#include "engine/math/pframe.hxx"

namespace york::engine {
    // Adds a local rigid transform to an Instance. World transforms are composed
    // through the nearest positional ancestors, even across non-positional nodes.
    class PositionalInstance : public Instance {
    public:
        explicit PositionalInstance(
            std::vector<ClassAttribute> classAttributes = {},
            InstanceType instanceType = InstanceType::Nothing,
            std::string name = {});

        [[nodiscard]] const PFrame &localPFrame() const noexcept { return localPFrame_; }
        [[nodiscard]] PFrame worldPFrame() const;
        [[nodiscard]] glm::vec3 worldPosition() const { return worldPFrame().position; }

        // Rejects non-finite positions and rotations, and zero-length quaternions.
        void setLocalPFrame(PFrame frame);
        void setPosition(glm::vec3 position);
        void setRotation(glm::quat rotation);

        Event<glm::vec3, glm::vec3> PositionChanged;
        Event<glm::quat, glm::quat> RotationChanged;
        Event<PFrame, PFrame> PFrameChanged;
        Event<PFrame, PFrame> WorldPFrameChanged;

        // `instance` as a PositionalInstance, or null. Tagged classes are
        // answered from their InstanceType; only untagged ones need a
        // dynamic_cast. Transform code runs this for every ancestor of every
        // body on every physics tick.
        [[nodiscard]] static PositionalInstance *cast(Instance *instance) noexcept {
            if (instance == nullptr) return nullptr;
            switch (instance->instanceType()) {
                case InstanceType::BasePart:
                case InstanceType::Part:
                case InstanceType::MeshPart:
                case InstanceType::Camera:
                case InstanceType::Light:
                    return static_cast<PositionalInstance *>(instance);
                case InstanceType::World:
                case InstanceType::Service:
                case InstanceType::Observer:
                case InstanceType::Sound:
                case InstanceType::Model:
                    return nullptr;
                case InstanceType::Nothing:
                    break;
            }
            return dynamic_cast<PositionalInstance *>(instance);
        }

    private:
        PFrame localPFrame_{};
    };
}

#endif // YORK_ENGINE_POSITIONAL_INSTANCE_HXX
