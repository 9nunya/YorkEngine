#ifndef YORK_RENDER_RESOURCE_ID_HXX
#define YORK_RENDER_RESOURCE_ID_HXX

#include <compare>
#include <cstdint>

namespace york::render {
    struct MeshId {
        uint64_t value{};
        auto operator<=>(const MeshId &) const = default;
    };

    struct MaterialId {
        uint64_t value{};
        auto operator<=>(const MaterialId &) const = default;
    };
}

#endif // YORK_RENDER_RESOURCE_ID_HXX
