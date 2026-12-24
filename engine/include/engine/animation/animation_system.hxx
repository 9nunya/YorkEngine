#ifndef YORK_ENGINE_ANIMATION_SYSTEM_HXX
#define YORK_ENGINE_ANIMATION_SYSTEM_HXX

#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <glm/vec3.hpp>

#include "engine/core/event.hxx"

namespace york::engine::physics::detail {
    class Workers;
}

namespace york::engine {
    class AnimatorInstance;
    class Instance;
    class MeshPartInstance;
    class MotionMatcherInstance;
    class World;

    // Event-maintained set of the Animators, MotionMatchers and MeshParts in
    // one World. update() runs every MotionMatcher (the base pose), then
    // every Animator over it; prepareRender() deforms skinned meshes.
    class AnimationSystem {
    public:
        explicit AnimationSystem(World &world);
        ~AnimationSystem();
        AnimationSystem(const AnimationSystem &) = delete;
        AnimationSystem &operator=(const AnimationSystem &) = delete;

        // Advances and applies every Animator, then fires the track events
        // (Stopped, DidLoop, Ended) once the whole World is posed.
        void update(float deltaSeconds);
        // CPU skinning for every MeshPart whose pose changed, and a cloth
        // step for every cloth garment (in parallel; garments farther than
        // ClothRange from `eye` hold still on their skinned pose). Once per
        // frame before rendering.
        void prepareRender(std::optional<glm::vec3> eye = std::nullopt);
        // Its threads, idle outside prepareRender: a frame's vertices are
        // copied with them. Null until the first prepareRender.
        [[nodiscard]] physics::detail::Workers *workers() const noexcept { return clothWorkers_.get(); }
        static constexpr float ClothRange = 30.0f;

        [[nodiscard]] std::size_t animatorCount() const noexcept { return animators_.size(); }
        // Animators that failed this frame (bad clip data). Each failing
        // Animator is skipped; the others still play.
        [[nodiscard]] std::vector<std::string> takeDiagnostics() { return std::exchange(diagnostics_, {}); }

    private:
        void track(Instance &instance);
        void untrack(Instance &instance);

        struct TrackedMesh {
            Event<>::Connection skinChanged;
        };

        World &world_;
        Event<Instance *, Instance *>::Connection descendantAdded_;
        Event<Instance *, Instance *>::Connection descendantRemoving_;
        std::vector<AnimatorInstance *> animators_;
        std::vector<MotionMatcherInstance *> matchers_;
        std::unordered_map<MeshPartInstance *, TrackedMesh> meshes_;
        float clothSeconds_{0.0f};
        std::unique_ptr<physics::detail::Workers> clothWorkers_;
        std::vector<MeshPartInstance *> cloth_;
        std::vector<MeshPartInstance *> skinQueue_;
        std::vector<std::string> clothErrors_;
        std::vector<std::string> diagnostics_;
    };
}

#endif // YORK_ENGINE_ANIMATION_SYSTEM_HXX
