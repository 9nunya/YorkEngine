#include "engine/physics/instances/constraints/weld_constraint.hxx"

#include <utility>

namespace york::engine {
    WeldConstraint::WeldConstraint(std::string name)
        : Constraint{ConstraintKind::Weld, std::move(name)} {}
}
