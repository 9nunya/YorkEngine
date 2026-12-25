#ifndef YORK_PHYSICS_SOLVER_HXX
#define YORK_PHYSICS_SOLVER_HXX

#include <functional>
#include <utility>
#include <vector>

#include "engine/physics/detail/collision.hxx"
#include "engine/physics/detail/constraints.hxx"
#include "engine/physics/detail/solver_options.hxx"
#include "engine/physics/detail/workers.hxx"

namespace york::engine::physics::detail {
    struct SolverBody {
        RigidBody *body;
    };

    // Cache contains the previous substep's contacts. Entries reference tracked
    // bodies and must be discarded when bodies or collider descriptions change.
    using ContactCache = std::vector<Contact>;

    // Scratch shared across a tick's substeps. Static colliders (including
    // the terrain patches) cannot change until the next tick.
    struct SolverMassFrame {
        glm::mat3 inertia;
        glm::vec3 center;
    };

    // Spreads activity over the edges between bodies, visiting each edge a fixed number of
    // times. An active body (awake dynamic, or moving kinematic) wakes the sleeping dynamic
    // bodies it is linked to, and those wake theirs. Which bodies end up awake does not
    // depend on the order the links were added in.
    class WakeFrontier {
    public:
        void clear();
        // Only links with a sleeping end can matter; the others cost two flag tests.
        void link(RigidBody &a, RigidBody &b) {
            if (a.sleeping || b.sleeping) add(a, b);
        }
        // Wakes a body whatever it is linked to.
        void wake(RigidBody &body);
        void spread();
        [[nodiscard]] static bool active(const RigidBody &body);
    private:
        void add(RigidBody &a, RigidBody &b);
        std::vector<std::pair<RigidBody *, RigidBody *>> links_; // both ends asleep when added
        // links_ sorted by first end, both directions of each link present.
        [[nodiscard]] static bool before(const std::pair<RigidBody *, RigidBody *> &link, const RigidBody *body) {
            return std::less<const RigidBody *>{}(link.first, body);
        }
        std::vector<RigidBody *> frontier_;
    };

    struct SubstepCache {
        WakeFrontier wakes;
        SolverOptions options; // numerical alternatives selected for this simulation
        // Prepared once after integration/CCD; the velocity solve only changes velocities.
        std::vector<SolverMassFrame> massFrames;
        std::vector<unsigned char> massFrameReady;
        std::vector<std::vector<Contact>> collisionBatches;

        std::vector<Aabb> boxes;
        std::vector<std::span<const Aabb>> byBody;
        std::vector<RigidBody *> pointers;
        // Body index and offset into boxes for the only bounds that can change
        // between the tick's substeps.
        std::vector<std::pair<std::size_t, std::size_t>> movingBounds;
        StaticBroadphase staticBroadphase;
        std::vector<std::uint64_t> suppressed;
        bool filtersDirty{true};

        // Identifies the static world the cached boxes and broadphase were built
        // from. While `epoch` equals `builtEpoch` (and the body list is the same)
        // only the moving bounds are recomputed.
        std::uint64_t epoch{0};
        std::uint64_t builtEpoch{~std::uint64_t{0}};
        std::uint64_t staticRebuilds{0};

        void beginTick() {
            if (epoch != builtEpoch) byBody.clear();
            filtersDirty = true;
        }
    };

    struct SolverDiagnostics {
        std::size_t candidatePairs{};
        std::size_t contactPoints{};
        float maxPenetration{};
        double collisionMilliseconds{};
        double solverMilliseconds{};
        std::size_t islands{};
    };

    // Evaluate whole contact islands once per fixed tick, not once per substep.
    void updateSleeping(const std::vector<SolverBody> &bodies, const ContactCache &contacts,
                        const std::vector<SolverConstraint *> &constraints,
                        glm::vec3 gravity, float deltaTime);

    void simulateSubstep(std::vector<SolverBody> &bodies, glm::vec3 gravity,
                         float deltaTime, unsigned iterations, ContactCache &cache,
                         SolverDiagnostics &diagnostics, std::vector<SolverConstraint *> &constraints,
                         Workers &workers, bool useSimd, SubstepCache &scratch);
}

#endif // YORK_PHYSICS_SOLVER_HXX
