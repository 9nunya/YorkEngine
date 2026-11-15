#ifndef YORK_ENGINE_PHYSICS_CONSTRAINTS_WELD_CONSTRAINT_HXX
#define YORK_ENGINE_PHYSICS_CONSTRAINTS_WELD_CONSTRAINT_HXX

#include "engine/physics/instances/constraints/constraint.hxx"

namespace york::engine {
    // Locks attachment positions and orientations together.
    class WeldConstraint final : public Constraint {
    public:
        explicit WeldConstraint(std::string name = "WeldConstraint");
    };
}

#endif // YORK_ENGINE_PHYSICS_CONSTRAINTS_WELD_CONSTRAINT_HXX
