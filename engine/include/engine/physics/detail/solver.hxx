#ifndef YORK_PHYSICS_SOLVER_HXX
#define YORK_PHYSICS_SOLVER_HXX

#include <vector>

#include "engine/physics/detail/collision.hxx"
#include "engine/physics/detail/constraints.hxx"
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

    struct SubstepCache {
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

        void beginTick() {
            byBody.clear();
            filtersDirty = true;
        }
    };

    struct SolverDiagnostics {
        std::size_t candidatePairs{};
        std::size_t contactPoints{};
        float maxPenetration{};
        double collisionMilliseconds{};
        double solverMilliseconds{};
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
