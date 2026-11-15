#ifndef YORK_ENGINE_PHYSICS_ATTACHMENT_HXX
#define YORK_ENGINE_PHYSICS_ATTACHMENT_HXX

#include <string>

#include "engine/core/positional_instance.hxx"

namespace york::engine {
    class PhysicalInstance;

    // The local frame is relative to the nearest positional ancestor.
    class Attachment final : public PositionalInstance {
    public:
        explicit Attachment(std::string name = "Attachment");
        [[nodiscard]] PhysicalInstance *physicalOwner() const noexcept;
    };
}

#endif // YORK_ENGINE_PHYSICS_ATTACHMENT_HXX
