#ifndef YORK_ENGINE_ANIMATOR_INSTANCE_HXX
#define YORK_ENGINE_ANIMATOR_INSTANCE_HXX

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <glm/gtc/quaternion.hpp>

#include "engine/animation/animation_track.hxx"
#include "engine/core/instance.hxx"
#include "engine/math/pframe.hxx"

namespace york::engine {
    class CameraInstance;
    class MeshPartInstance;
    class MotorConstraint;
    class PositionalInstance;

    // Plays AnimationTracks onto the Instance it is parented to (the rig).
    // Every clip target is matched by name against the rig's descendants:
    //
    //   - a joint of a skinned MeshPart gets the blended local transform;
    //   - a MotorConstraint gets the clip's rotation away from its rest pose
    //     as its target. Motor attachments are assumed world-aligned at
    //     rest, as a procedurally built rig makes them, so an identity
    //     target is the rest pose;
    //   - otherwise a positional Instance (a Part, a Camera) gets the
    //     transform as its local PFrame, and a Camera its field of view.
    //
    // Channels blend independently. Within a priority tracks share by
    // weight; that priority takes min(total weight, 1) of what higher ones
    // left and passes the rest down, ending at the base pose: the skeleton
    // rest for joints, and for everything else the value the target had
    // when no animation drove it (a script's own motor target, say).
    class AnimatorInstance final : public Instance {
    public:
        explicit AnimatorInstance(std::string name = "Animator");
        ~AnimatorInstance() override;

        // A new track for `clip`, stopped, at time 0.
        [[nodiscard]] std::shared_ptr<AnimationTrack> loadAnimation(
            std::shared_ptr<const AnimationClip> clip, std::string name = {});
        [[nodiscard]] std::vector<std::shared_ptr<AnimationTrack>> playingTracks() const;
        void stopAll(float fadeTime = AnimationTrack::kDefaultFadeTime);

        // Rotation from the clips' model space to the rig's, applied to
        // motor targets. Blender characters face -Y, which glTF exports as
        // +Z; a rig facing -Z wants a half turn about Y here.
        [[nodiscard]] const glm::quat &clipRotation() const noexcept { return clipRotation_; }
        void setClipRotation(glm::quat rotation);

        // Advances every track, blends and writes the pose. Track events are
        // left pending; the AnimationSystem fires them after all Animators.
        void update(float deltaSeconds);
        // Tracks with events queued by the last update.
        void collectPendingEvents(std::vector<std::shared_ptr<AnimationTrack>> &out) const;
        void discardPendingEvents();

        // What the last update wrote for a target: a joint's or Instance's
        // local transform, or a motor's target. nullopt when nothing drives
        // it. Lets a script blend animation into its own motor control.
        [[nodiscard]] std::optional<PFrame> evaluatedPFrame(std::string_view target) const;

        // Bindings are found again on the next update (a rig was rebuilt or
        // renamed under the Animator).
        void invalidateBindings() noexcept { bindingsDirty_ = true; }

        // One track's value for one channel of one target, in a frame.
        struct Contribution;

    private:
        struct Binding;

        void connectRig();
        void rebuildBindings();
        void release(Binding &binding);

        std::vector<std::shared_ptr<AnimationTrack>> tracks_;
        std::unordered_map<std::string, std::unique_ptr<Binding>> bindings_;
        Instance *rig_{};
        Event<Instance *, Instance *>::Connection ancestryChanged_;
        Event<Instance *, Instance *>::Connection rigDescendantAdded_;
        Event<Instance *, Instance *>::Connection rigDescendantRemoving_;
        glm::quat clipRotation_{1.0f, 0.0f, 0.0f, 0.0f};
        bool bindingsDirty_{true};
    };
}

#endif // YORK_ENGINE_ANIMATOR_INSTANCE_HXX
