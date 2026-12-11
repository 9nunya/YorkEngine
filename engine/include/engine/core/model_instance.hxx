#ifndef YORK_ENGINE_MODEL_INSTANCE_HXX
#define YORK_ENGINE_MODEL_INSTANCE_HXX

#include <optional>
#include <string>
#include <vector>

#include <glm/glm.hpp>

#include "engine/core/instance.hxx"
#include "engine/math/pframe.hxx"

namespace york::engine {
    class BasePart;
    class PositionalInstance;

    // Groups Instances (parts, constraints, scripts' rigs, other Models) and
    // moves them as one. A Model is not positional itself: its children keep
    // their own frames. Its pivot is its PrimaryPart's frame when it has
    // one, otherwise the WorldPivot it stores; PivotTo moves everything so
    // the pivot lands on the target.
    class ModelInstance final : public Instance {
    public:
        explicit ModelInstance(std::string name = "Model");
        ~ModelInstance() override;

        // A BasePart inside this Model, or null. Cleared when the part leaves
        // the Model or is destroyed.
        [[nodiscard]] BasePart *primaryPart() const noexcept { return primaryPart_; }
        // Throws std::invalid_argument for a part outside this Model.
        void setPrimaryPart(BasePart *part);

        // The stored pivot, used while there is no PrimaryPart. Until it is
        // set, the first part added puts it at the centre of the Model's
        // bounding box, as grouping parts into a Model would.
        [[nodiscard]] const PFrame &worldPivot() const noexcept { return worldPivot_; }
        void setWorldPivot(PFrame pivot);

        [[nodiscard]] PFrame pivot() const;
        // Moves every positional Instance in the Model (with its subtree) by
        // the rigid motion that takes the pivot to `target`.
        void pivotTo(PFrame target);
        void translateBy(glm::vec3 offset);
        // Puts the pivot at `position`, keeping its orientation.
        void moveTo(glm::vec3 position);

        struct BoundingBox {
            // Centre of the box, oriented like the pivot.
            PFrame frame;
            glm::vec3 size{0.0f};
        };
        // The box around every BasePart in the Model, in the pivot's
        // orientation. A Model without parts gives a zero box at its pivot.
        [[nodiscard]] BoundingBox boundingBox() const;
        [[nodiscard]] glm::vec3 extentsSize() const { return boundingBox().size; }

        // Positional Instances whose frames are not relative to another one
        // in this Model: what pivotTo moves.
        [[nodiscard]] std::vector<PositionalInstance *> pivotRoots() const;

        Event<> PrimaryPartChanged;
        Event<PFrame, PFrame> WorldPivotChanged;

    private:
        void clearPrimaryPart();

        BasePart *primaryPart_{};
        PFrame worldPivot_{};
        bool pivotSet_{false};
        Event<Instance *>::Connection primaryDestroying_;
        Event<Instance *, Instance *>::Connection descendantRemoving_;
        Event<Instance *, Instance *>::Connection descendantAdded_;
    };
}

#endif // YORK_ENGINE_MODEL_INSTANCE_HXX
