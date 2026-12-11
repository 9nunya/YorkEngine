#include "engine/physics/instances/attachment.hxx"

#include <utility>

#include "engine/physics/instances/physical_instance.hxx"

namespace york::engine {
    Attachment::Attachment(std::string name)
        : PositionalInstance{{}, InstanceType::Nothing, std::move(name)} {}

    PhysicalInstance *Attachment::physicalOwner() const noexcept {
        for (Instance *ancestor = parent(); ancestor != nullptr; ancestor = ancestor->parent()) {
            // Parts are tagged; other tagged classes are never physical. Only an
            // untagged ancestor needs the cast (constraints ask this every tick).
            switch (ancestor->instanceType()) {
                case InstanceType::BasePart:
                case InstanceType::Part:
                case InstanceType::MeshPart:
                    return static_cast<PhysicalInstance *>(ancestor);
                case InstanceType::Nothing:
                    if (auto *physical = dynamic_cast<PhysicalInstance *>(ancestor))
                        return physical;
                    break;
                default:
                    break;
            }
        }
        return nullptr;
    }
}
