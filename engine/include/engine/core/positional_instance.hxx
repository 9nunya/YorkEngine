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

    private:
        PFrame localPFrame_{};
    };
}

#endif // YORK_ENGINE_POSITIONAL_INSTANCE_HXX
