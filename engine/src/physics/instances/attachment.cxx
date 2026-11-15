#include "engine/physics/instances/attachment.hxx"

#include <utility>

#include "engine/physics/instances/physical_instance.hxx"

namespace york::engine {
    Attachment::Attachment(std::string name)
        : PositionalInstance{{}, InstanceType::Nothing, std::move(name)} {}

    PhysicalInstance *Attachment::physicalOwner() const noexcept {
        for (Instance *ancestor = parent(); ancestor != nullptr; ancestor = ancestor->parent()) {
            if (auto *physical = dynamic_cast<PhysicalInstance *>(ancestor))
                return physical;
        }
        return nullptr;
    }
}
