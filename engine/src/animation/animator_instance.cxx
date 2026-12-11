#include "engine/animation/animator_instance.hxx"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

#include "engine/animation/motion_matcher_instance.hxx"
#include "engine/physics/instances/constraints/motor_constraint.hxx"
#include "engine/render/camera_instance.hxx"
#include "engine/render/mesh_part_instance.hxx"

namespace york::engine {
    namespace {
        constexpr glm::quat kIdentity{1.0f, 0.0f, 0.0f, 0.0f};

        [[nodiscard]] glm::vec4 xyzw(const glm::quat &q) { return {q.x, q.y, q.z, q.w}; }

        [[nodiscard]] bool nearlyEqual(const PFrame &a, const PFrame &b) {
            constexpr float epsilon = 1.0e-5f;
            const glm::vec3 dp = glm::abs(a.position - b.position);
            const float dq = std::abs(glm::dot(a.rotation, b.rotation));
            return dp.x <= epsilon && dp.y <= epsilon && dp.z <= epsilon && dq >= 1.0f - epsilon;
        }

        // Weighted sum of one channel across priorities. `sum` is what the
        // contributions add up to; `remaining` is the share left for the
        // base. Quaternions are aligned to the first contribution so a sum
        // never cancels across the double cover.
        struct Blend {
            glm::vec4 sum{0.0f};
            float remaining{1.0f};
            bool any{false};
        };

        [[nodiscard]] glm::vec4 resolve(const Blend &blend, glm::vec4 base, const bool quaternion) {
            if (quaternion) {
                if (glm::dot(blend.sum, base) < 0.0f)
                    base = -base;
                const glm::vec4 value = blend.sum + blend.remaining * base;
                const float length = glm::length(value);
                return length > 1.0e-8f ? value / length : base;
            }
            return blend.sum + blend.remaining * base;
        }
    }

    struct AnimatorInstance::Contribution {
        AnimationPriority priority{};
        float weight{};
        glm::vec4 value{0.0f};
    };

    struct AnimatorInstance::Binding {
        std::vector<std::pair<MeshPartInstance *, uint32_t>> joints;
        MotorConstraint *motor{};
        PositionalInstance *positional{};
        CameraInstance *camera{};

        // Per frame, per channel: absolute local values, and motor offsets.
        std::vector<Contribution> translation, rotation, scale, fieldOfView;
        std::vector<Contribution> motorTranslation, motorRotation;

        // Base values and what this Animator last wrote, so a value someone
        // else set in between becomes the new base instead of feeding back.
        std::optional<PFrame> motorBase, motorWritten;
        std::optional<PFrame> positionalBase, positionalWritten;
        std::optional<float> fieldOfViewBase, fieldOfViewWritten;
        bool jointsDriven{};
        std::optional<PFrame> evaluated;

        void clearContributions() {
            translation.clear();
            rotation.clear();
            scale.clear();
            fieldOfView.clear();
            motorTranslation.clear();
            motorRotation.clear();
        }

        [[nodiscard]] bool hasSink() const noexcept {
            return !joints.empty() || motor != nullptr || positional != nullptr;
        }

        // Each puts one sink back to its base when it still holds what this
        // Animator wrote (a script's newer value wins), then forgets it.
        void restoreJoints(const MeshPartInstance *only = nullptr) {
            if (!jointsDriven)
                return;
            for (auto &[mesh, joint] : joints)
                if ((only == nullptr || mesh == only) && mesh->skinned() &&
                    joint < mesh->skin()->skeleton->jointCount())
                    mesh->setJointLocal(joint, mesh->skin()->skeleton->rest(joint));
            if (only == nullptr)
                jointsDriven = false;
        }
        void restoreMotor() {
            if (motor != nullptr && motorBase && motorWritten && nearlyEqual(motor->target(), *motorWritten))
                motor->setTarget(*motorBase);
            motorBase.reset();
            motorWritten.reset();
        }
        void restorePositional() {
            if (positional != nullptr && positionalBase && positionalWritten &&
                nearlyEqual(positional->localPFrame(), *positionalWritten))
                positional->setLocalPFrame(*positionalBase);
            positionalBase.reset();
            positionalWritten.reset();
        }
        void restoreCamera() {
            if (camera != nullptr && fieldOfViewBase && fieldOfViewWritten &&
                std::abs(camera->fieldOfViewRadians() - *fieldOfViewWritten) < 1.0e-6f)
                camera->setPerspective(*fieldOfViewBase, camera->nearPlane(), camera->farPlane());
            fieldOfViewBase.reset();
            fieldOfViewWritten.reset();
        }
    };

    namespace {
        // Inside a subtree being destroyed: nothing in it may be written.
        [[nodiscard]] bool goingAway(const Instance *instance) {
            for (; instance != nullptr; instance = instance->parent())
                if (instance->isDestroying() || instance->isDestroyed())
                    return true;
            return false;
        }

        // A MotionMatcher beside this Animator poses the mesh first every
        // frame, so the joints' current pose (not the skeleton rest) is the
        // base tracks blend over and the pose they leave behind.
        [[nodiscard]] bool matchedRig(const Instance *rig) {
            if (rig == nullptr)
                return false;
            for (const Instance *child : rig->children())
                if (const auto *matcher = dynamic_cast<const MotionMatcherInstance *>(child);
                    matcher != nullptr && matcher->enabled() && matcher->matcher() != nullptr)
                    return true;
            return false;
        }
    }

    AnimatorInstance::AnimatorInstance(std::string name)
        : Instance{{}, InstanceType::Nothing, std::move(name)} {
        ancestryChanged_ = AncestryChanged.connect([this](Instance *, Instance *) { connectRig(); });
    }

    AnimatorInstance::~AnimatorInstance() {
        ancestryChanged_.disconnect();
        rigDescendantAdded_.disconnect();
        rigDescendantRemoving_.disconnect();
    }

    void AnimatorInstance::connectRig() {
        rigDescendantAdded_.disconnect();
        rigDescendantRemoving_.disconnect();
        // Leaving the old rig restores what this Animator was driving there.
        for (auto &[name, binding] : bindings_)
            if (binding)
                release(*binding);
        bindings_.clear();
        rig_ = parent();
        bindingsDirty_ = true;
        if (rig_ == nullptr)
            return;
        rigDescendantAdded_ = rig_->DescendantAdded.connect(
            [this](Instance *, Instance *) { bindingsDirty_ = true; });
        rigDescendantRemoving_ = rig_->DescendantRemoving.connect(
            [this](Instance *, Instance *descendant) {
                // Forget a sink before it can dangle. One that is only moving
                // (reparented, possibly within the rig) is put back to its
                // base first, so a re-bind captures the script's value and
                // not the animated one; a dying one is just forgotten.
                const bool dying = goingAway(descendant);
                for (auto &[name, binding] : bindings_) {
                    if (!binding)
                        continue;
                    if (!dying)
                        if (auto *mesh = dynamic_cast<MeshPartInstance *>(descendant))
                            binding->restoreJoints(mesh);
                    std::erase_if(binding->joints, [descendant](const auto &joint) {
                        return joint.first == descendant;
                    });
                    // Compare as Instance*: a multiply inherited class's
                    // derived pointer need not share the Instance address.
                    if (binding->motor != nullptr && static_cast<Instance *>(binding->motor) == descendant) {
                        if (!dying) binding->restoreMotor();
                        binding->motor = nullptr;
                        binding->motorBase.reset();
                        binding->motorWritten.reset();
                    }
                    if (binding->positional != nullptr && static_cast<Instance *>(binding->positional) == descendant) {
                        if (!dying) binding->restorePositional();
                        binding->positional = nullptr;
                        binding->positionalBase.reset();
                        binding->positionalWritten.reset();
                    }
                    if (binding->camera != nullptr && static_cast<Instance *>(binding->camera) == descendant) {
                        if (!dying) binding->restoreCamera();
                        binding->camera = nullptr;
                        binding->fieldOfViewBase.reset();
                        binding->fieldOfViewWritten.reset();
                    }
                }
                bindingsDirty_ = true;
            });
    }

    std::shared_ptr<AnimationTrack> AnimatorInstance::loadAnimation(
        std::shared_ptr<const AnimationClip> clip, std::string name) {
        if (!clip)
            throw std::invalid_argument("LoadAnimation needs an animation clip");
        if (name.empty())
            name = clip->name();
        // Forget tracks nobody holds that have finished.
        std::erase_if(tracks_, [](const std::shared_ptr<AnimationTrack> &track) {
            return track.use_count() == 1 && track->idle() && !track->hasPendingEvents();
        });
        if (tracks_.size() >= 256)
            throw std::length_error("an Animator can hold at most 256 loaded tracks");
        auto track = std::make_shared<AnimationTrack>(std::move(clip), std::move(name));
        tracks_.push_back(track);
        // Names may have been set after parenting; look again.
        bindingsDirty_ = true;
        return track;
    }

    std::vector<std::shared_ptr<AnimationTrack>> AnimatorInstance::playingTracks() const {
        std::vector<std::shared_ptr<AnimationTrack>> result;
        for (const auto &track : tracks_)
            if (track->isPlaying())
                result.push_back(track);
        return result;
    }

    void AnimatorInstance::stopAll(const float fadeTime) {
        for (const auto &track : tracks_)
            track->stop(fadeTime);
    }

    void AnimatorInstance::setClipRotation(const glm::quat rotation) {
        const float length = glm::length(glm::vec4{rotation.x, rotation.y, rotation.z, rotation.w});
        if (!std::isfinite(length) || length < 1.0e-6f)
            throw std::invalid_argument("ClipRotation must be a finite, non-zero rotation");
        clipRotation_ = rotation / length;
    }

    void AnimatorInstance::rebuildBindings() {
        bindingsDirty_ = false;
        // Names every loaded clip animates.
        std::unordered_map<std::string, std::unique_ptr<Binding>> next;
        for (const auto &track : tracks_)
            for (const AnimationClip::Target &target : track->clip()->targets())
                next.try_emplace(target.name, nullptr);
        if (rig_ == nullptr || next.empty()) {
            for (auto &[name, binding] : bindings_)
                release(*binding);
            bindings_.clear();
            return;
        }
        for (auto &[name, binding] : next) {
            // Keep base state across a rebuild; sinks are found again.
            if (const auto previous = bindings_.find(name); previous != bindings_.end())
                binding = std::move(previous->second);
            else
                binding = std::make_unique<Binding>();
            binding->joints.clear();
        }
        std::unordered_map<std::string, std::pair<MotorConstraint *, PositionalInstance *>> found;
        std::unordered_map<std::string, CameraInstance *> cameras;
        // The rig's descendants, but not into a nested rig that has its own
        // Animator (a carried character): that one poses it.
        std::vector<Instance *> scope;
        // The rig itself counts: an Animator directly under a skinned
        // MeshPart poses that mesh.
        if (dynamic_cast<MeshPartInstance *>(rig_) != nullptr)
            scope.push_back(rig_);
        const auto collect = [&](const auto &self, const Instance &parent) -> void {
            for (Instance *child : parent.children()) {
                if (child == this)
                    continue;
                bool ownAnimator = false;
                for (const Instance *grandchild : child->children())
                    if (grandchild != this && dynamic_cast<const AnimatorInstance *>(grandchild) != nullptr)
                        ownAnimator = true;
                if (ownAnimator)
                    continue;
                scope.push_back(child);
                self(self, *child);
            }
        };
        collect(collect, *rig_);
        for (Instance *descendant : scope) {
            if (auto *mesh = dynamic_cast<MeshPartInstance *>(descendant); mesh != nullptr && mesh->skinned()) {
                const Skeleton &skeleton = *mesh->skin()->skeleton;
                for (uint32_t joint = 0; joint < skeleton.jointCount(); ++joint)
                    if (const auto binding = next.find(skeleton.jointName(joint)); binding != next.end())
                        binding->second->joints.emplace_back(mesh, joint);
            }
            const auto binding = next.find(descendant->name());
            if (binding == next.end())
                continue;
            auto &[motor, positional] = found[descendant->name()];
            if (auto *asMotor = dynamic_cast<MotorConstraint *>(descendant); asMotor != nullptr && motor == nullptr)
                motor = asMotor;
            else if (auto *asPositional = PositionalInstance::cast(descendant);
                     asPositional != nullptr && positional == nullptr)
                positional = asPositional;
            if (auto *camera = dynamic_cast<CameraInstance *>(descendant); camera != nullptr && !cameras.contains(descendant->name()))
                cameras[descendant->name()] = camera;
        }

        for (auto &[name, binding] : next) {
            auto [motor, positional] = found.contains(name) ? found[name] : std::pair<MotorConstraint *, PositionalInstance *>{};
            // A name a joint or motor answers to never also moves an
            // Instance of that name: the ragdoll's Part of the same name is
            // the motor's body, and physics owns where it is.
            if (!binding->joints.empty() || motor != nullptr)
                positional = nullptr;
            // A sink the binding no longer uses (shadowed by a joint or motor
            // of the same name, or replaced) goes back to its base.
            if (binding->motor != motor)
                binding->restoreMotor();
            if (binding->positional != positional)
                binding->restorePositional();
            CameraInstance *camera = cameras.contains(name) ? cameras[name] : nullptr;
            if (binding->camera != camera)
                binding->restoreCamera();
            binding->motor = motor;
            binding->positional = positional;
            binding->camera = camera;
        }
        // Names no clip animates any more go back to their base.
        for (auto &[name, binding] : bindings_)
            if (binding && !next.contains(name))
                release(*binding);
        bindings_ = std::move(next);
    }

    void AnimatorInstance::release(Binding &binding) {
        // With a matcher on the rig its pose is already the base: snapping to
        // rest here would flash a bind pose for a frame.
        if (matchedRig(rig_))
            binding.jointsDriven = false;
        else
            binding.restoreJoints();
        binding.restoreMotor();
        binding.restorePositional();
        binding.restoreCamera();
        binding.evaluated.reset();
    }

    namespace {
        // Highest priority first; each priority takes min(sum, 1) of what is
        // left and splits it by weight.
        [[nodiscard]] Blend accumulate(std::vector<AnimatorInstance::Contribution> &contributions,
                                       const bool quaternion) {
            Blend result;
            if (contributions.empty())
                return result;
            std::stable_sort(contributions.begin(), contributions.end(), [](const auto &a, const auto &b) {
                return a.priority > b.priority;
            });
            const glm::vec4 reference = contributions.front().value;
            std::size_t begin = 0;
            while (begin < contributions.size() && result.remaining > 1.0e-6f) {
                std::size_t end = begin;
                float total = 0.0f;
                while (end < contributions.size() && contributions[end].priority == contributions[begin].priority)
                    total += contributions[end++].weight;
                if (total > 1.0e-6f) {
                    const float share = result.remaining * std::min(total, 1.0f);
                    for (std::size_t i = begin; i < end; ++i) {
                        glm::vec4 value = contributions[i].value;
                        if (quaternion && glm::dot(value, reference) < 0.0f)
                            value = -value;
                        result.sum += value * (share * contributions[i].weight / total);
                    }
                    result.remaining -= share;
                    result.any = true;
                }
                begin = end;
            }
            result.remaining = std::max(result.remaining, 0.0f);
            return result;
        }
    }

    void AnimatorInstance::update(const float deltaSeconds) {
        for (const auto &track : tracks_)
            track->advance(deltaSeconds);
        if (bindingsDirty_ || rig_ != parent()) {
            if (rig_ != parent())
                connectRig();
            rebuildBindings();
        }
        if (bindings_.empty())
            return;

        for (auto &[name, binding] : bindings_)
            binding->clearContributions();

        const glm::quat clipRotation = clipRotation_;
        const glm::quat clipRotationInverse = glm::conjugate(clipRotation);
        const bool matched = matchedRig(rig_);
        for (const auto &track : tracks_) {
            if (!track->contributing())
                continue;
            const AnimationClip &clip = *track->clip();
            const float time = track->timePosition();
            const AnimationPriority priority = track->priority();
            const float trackWeight = track->weightCurrent();
            for (const AnimationClip::Target &target : clip.targets()) {
                const auto found = bindings_.find(target.name);
                if (found == bindings_.end())
                    continue;
                Binding &binding = *found->second;
                const float weight = trackWeight * track->jointWeight(target.name);
                if (weight <= 0.0f)
                    continue;
                const JointTransform local = clip.sampleTransform(target, time);
                if (target.translation)
                    binding.translation.push_back({priority, weight, glm::vec4{local.translation, 0.0f}});
                if (target.rotation)
                    binding.rotation.push_back({priority, weight, xyzw(local.rotation)});
                if (target.scale)
                    binding.scale.push_back({priority, weight, glm::vec4{local.scale, 0.0f}});
                if (target.fieldOfView)
                    binding.fieldOfView.push_back({priority, weight, clip.sample(*target.fieldOfView, time)});
                if (binding.motor != nullptr) {
                    // Offset from the clip's rest, in the parent's rest axes
                    // (model space), then into the rig's axes.
                    const glm::quat parent = target.parentRotation;
                    if (target.rotation) {
                        const glm::quat offset = parent * (local.rotation * glm::conjugate(target.rest.rotation)) *
                                                 glm::conjugate(parent);
                        binding.motorRotation.push_back(
                            {priority, weight, xyzw(glm::normalize(clipRotation * offset * clipRotationInverse))});
                    }
                    if (target.translation) {
                        const glm::vec3 offset = clipRotation * (parent * (local.translation - target.rest.translation));
                        binding.motorTranslation.push_back({priority, weight, glm::vec4{offset, 0.0f}});
                    }
                }
            }
        }

        for (auto &[name, entry] : bindings_) {
            Binding &binding = *entry;
            Blend translation = accumulate(binding.translation, false);
            Blend rotation = accumulate(binding.rotation, true);
            Blend scale = accumulate(binding.scale, false);
            Blend fieldOfView = accumulate(binding.fieldOfView, false);
            const bool driven = translation.any || rotation.any || scale.any;

            if (!driven && !fieldOfView.any) {
                if (binding.jointsDriven || binding.motorWritten || binding.positionalWritten || binding.fieldOfViewWritten)
                    release(binding);
                continue;
            }

            // Skinned joints: the skeleton's rest is the base.
            if (driven) {
                for (auto &[mesh, joint] : binding.joints) {
                    // A MeshPart whose skin changed since binding waits for
                    // the rebuild the AnimationSystem asks for.
                    if (!mesh->skinned() || joint >= mesh->skin()->skeleton->jointCount())
                        continue;
                    const JointTransform &rest =
                        matched ? mesh->jointLocal(joint) : mesh->skin()->skeleton->rest(joint);
                    const JointTransform pose{
                        glm::vec3{resolve(translation, glm::vec4{rest.translation, 0.0f}, false)},
                        quatFromXyzw(resolve(rotation, xyzw(rest.rotation), true)),
                        glm::vec3{resolve(scale, glm::vec4{rest.scale, 0.0f}, false)},
                    };
                    mesh->setJointLocal(joint, pose);
                    binding.evaluated = PFrame{pose.translation, pose.rotation};
                }
                binding.jointsDriven = driven && !binding.joints.empty();
            }

            if (binding.motor != nullptr) {
                Blend offsetTranslation = accumulate(binding.motorTranslation, false);
                Blend offsetRotation = accumulate(binding.motorRotation, true);
                if (offsetTranslation.any || offsetRotation.any) {
                    const PFrame current = binding.motor->target();
                    if (!binding.motorWritten || !nearlyEqual(current, *binding.motorWritten))
                        binding.motorBase = current;
                    const PFrame &base = *binding.motorBase;
                    const PFrame target{
                        glm::vec3{resolve(offsetTranslation, glm::vec4{base.position, 0.0f}, false)},
                        quatFromXyzw(resolve(offsetRotation, xyzw(base.rotation), true)),
                    };
                    binding.motor->setTarget(target);
                    binding.motorWritten = binding.motor->target();
                    binding.evaluated = target;
                }
            }

            if (binding.positional != nullptr && driven) {
                const PFrame current = binding.positional->localPFrame();
                if (!binding.positionalWritten || !nearlyEqual(current, *binding.positionalWritten))
                    binding.positionalBase = current;
                const PFrame &base = *binding.positionalBase;
                const PFrame frame{
                    glm::vec3{resolve(translation, glm::vec4{base.position, 0.0f}, false)},
                    quatFromXyzw(resolve(rotation, xyzw(base.rotation), true)),
                };
                binding.positional->setLocalPFrame(frame);
                binding.positionalWritten = binding.positional->localPFrame();
                binding.evaluated = frame;
            }

            if (binding.camera != nullptr && fieldOfView.any) {
                const float current = binding.camera->fieldOfViewRadians();
                if (!binding.fieldOfViewWritten || std::abs(current - *binding.fieldOfViewWritten) > 1.0e-6f)
                    binding.fieldOfViewBase = current;
                const float value = resolve(fieldOfView, glm::vec4{*binding.fieldOfViewBase}, false).x;
                const float clamped = std::clamp(value, 1.0e-3f, glm::pi<float>() - 1.0e-3f);
                binding.camera->setPerspective(clamped, binding.camera->nearPlane(), binding.camera->farPlane());
                binding.fieldOfViewWritten = binding.camera->fieldOfViewRadians();
            }
        }
    }

    void AnimatorInstance::discardPendingEvents() {
        for (const auto &track : tracks_)
            track->discardPendingEvents();
    }

    void AnimatorInstance::collectPendingEvents(std::vector<std::shared_ptr<AnimationTrack>> &out) const {
        for (const auto &track : tracks_)
            if (track->hasPendingEvents())
                out.push_back(track);
    }

    std::optional<PFrame> AnimatorInstance::evaluatedPFrame(const std::string_view target) const {
        const auto found = bindings_.find(std::string{target});
        if (found == bindings_.end() || !found->second)
            return std::nullopt;
        return found->second->evaluated;
    }
}
