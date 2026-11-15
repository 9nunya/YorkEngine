#ifndef YORK_WORLD_HXX
#define YORK_WORLD_HXX

#include "engine/core/instance.hxx"

namespace york::engine {
    // The single authoritative Instance tree owned by Engine.
    class World final : public Instance {
    public:
        World() : Instance{{}, InstanceType::World, "World"} {}
    };
}

#endif // YORK_WORLD_HXX
