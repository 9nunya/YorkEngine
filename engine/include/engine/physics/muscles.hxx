#ifndef YORK_ENGINE_PHYSICS_MUSCLES_HXX
#define YORK_ENGINE_PHYSICS_MUSCLES_HXX

#include <cstdint>
#include <optional>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>



namespace york::engine::physics {
    // Muscles for a jointed figure, worked out by the engine once per fixed tick.
    //
    // Every joint has two motors: a muscle pulling the child bone to a target
    // rotation, and a zone that pushes back near the ends of the joint's range.
    // Each tick the muscle's target is led by the torque it has to give (what
    // hangs below the joint, or what the caller asks for), so that it settles on
    // the target instead of below it. Rotations are of the child's joint frame in
    // the parent's; the bend is about the joint frame's X axis.
    struct MuscleLimit {
        double lower{}, upper{};          // bend (rad)
        double lowerZone{1}, upperZone{1}; // how wide the zone inside each end is
        double swing{}, swingZone{1};
        double strength{};                // N m at the end of a zone
        double damping{};
    };

    struct MuscleBone {
        double mass{};
        glm::vec3 inertia{1.0f};          // about its own axes
        // This tick's state.
        glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
        glm::vec3 position{};
        bool dynamic{true};
        // Drawn to `spin` (rad/s, world) at `spinRate` (1/s), `spinHold` (0..1) of the way,
        // straight on its velocity: holds at any step, where a motor's damping on a light
        // bone does not. Kept until it is changed.
        glm::vec3 spin{};
        double spinRate{}, spinHold{};
    };

    struct MuscleJoint {
        std::uint32_t parent{}, child{};  // bones
        glm::quat parentFrame{1.0f, 0.0f, 0.0f, 0.0f}, childFrame{1.0f, 0.0f, 0.0f, 0.0f};
        glm::vec3 anchor{};               // in the parent's frame
        MuscleLimit limit;
        std::vector<std::uint32_t> carried; // the bones that hang from the joint, the child among them

        // What is asked of it; kept until it is changed.
        glm::quat target{1.0f, 0.0f, 0.0f, 0.0f};
        // Over the next `goalTicks` ticks the target goes to `goal`, evenly. For a caller
        // that decides less often than the physics ticks.
        glm::quat goal{1.0f, 0.0f, 0.0f, 0.0f};
        std::uint32_t goalTicks{};
        double stiffness{}, damping{};
        double yield{};                   // 0..1: given way, softer but as well damped
        std::optional<glm::vec3> torque;  // on the child bone (world), in place of what it carries
        glm::vec3 eased{};                // added to the torque after its making up for softening
        bool loose{false};                // holds only its twist about world up
        bool active{true};

        // What the motors are told.
        struct Command {
            float stiffness{}, damping{};
            glm::quat target{1.0f, 0.0f, 0.0f, 0.0f};
        } muscle, zone;
        double damped{};                  // the muscle's damping after its cap
    };

    struct MuscleRig {
        std::vector<MuscleBone> bones;
        std::vector<MuscleJoint> joints;
        // The solver delivers a motor's effort over a substep, softened by how
        // light the bones are. `compensate` makes up for that.
        double substep{1.0 / 960.0};
        double softest{3.0};              // how much softening damping may cost
        bool compensate{true};
        double leadMost{0.5};             // rad
    };

    // One tick: from the state of the bones to the commands. Touches only `rig`.
    void solveMuscles(MuscleRig &rig, glm::vec3 gravity);

    // The bone's angular velocity after `seconds` of being drawn to its `spin`.
    [[nodiscard]] glm::vec3 drawnSpin(const MuscleBone &bone, glm::vec3 angularVelocity, double seconds);
}

#endif // YORK_ENGINE_PHYSICS_MUSCLES_HXX
