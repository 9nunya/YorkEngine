#include "engine/core/model_instance.hxx"

#include <array>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

#include "engine/core/positional_instance.hxx"
#include "engine/render/base_part.hxx"

namespace york::engine {
    namespace {
        // The positional frame a positional Instance's local frame is
        // relative to: its nearest positional ancestor, or the world.
        [[nodiscard]] PFrame parentFrame(const Instance &instance) {
            for (Instance *ancestor = instance.parent(); ancestor != nullptr; ancestor = ancestor->parent())
                if (const auto *positional = PositionalInstance::cast(ancestor))
                    return positional->worldPFrame();
            return {};
        }

        [[nodiscard]] bool finite(const PFrame &frame) {
            return std::isfinite(frame.position.x) && std::isfinite(frame.position.y) &&
                   std::isfinite(frame.position.z) && std::isfinite(frame.rotation.w) &&
                   std::isfinite(frame.rotation.x) && std::isfinite(frame.rotation.y) &&
                   std::isfinite(frame.rotation.z) && glm::length(frame.rotation) > 1.0e-6f;
        }

        void collectParts(const Instance &instance, std::vector<const BasePart *> &out) {
            for (Instance *child : instance.children()) {
                if (const auto *part = dynamic_cast<const BasePart *>(child))
                    out.push_back(part);
                collectParts(*child, out);
            }
        }
    }

    ModelInstance::ModelInstance(std::string name)
        : Instance{{}, InstanceType::Model, std::move(name)} {
        // A PrimaryPart leaving the Model (reparented out or destroyed) is
        // no longer its PrimaryPart. Removal fires for the subtree root.
        descendantRemoving_ = DescendantRemoving.connect([this](Instance *, Instance *subtree) {
            if (primaryPart_ == nullptr)
                return;
            for (const Instance *at = primaryPart_; at != nullptr; at = at->parent()) {
                if (at == subtree) {
                    clearPrimaryPart();
                    return;
                }
                if (at == this)
                    return;
            }
        });
        descendantAdded_ = DescendantAdded.connect([this](Instance *, Instance *) {
            if (pivotSet_ || primaryPart_ != nullptr)
                return;
            std::vector<const BasePart *> parts;
            collectParts(*this, parts);
            if (parts.empty())
                return;
            // Measured against the identity pivot it has until now.
            setWorldPivot(PFrame{boundingBox().frame.position, glm::quat{1.0f, 0.0f, 0.0f, 0.0f}});
        });
    }

    ModelInstance::~ModelInstance() {
        primaryDestroying_.disconnect();
        descendantRemoving_.disconnect();
        descendantAdded_.disconnect();
    }

    void ModelInstance::clearPrimaryPart() {
        if (primaryPart_ == nullptr)
            return;
        // Keep the pivot where it was: it becomes the stored WorldPivot.
        worldPivot_ = primaryPart_->worldPFrame();
        primaryDestroying_.disconnect();
        primaryPart_ = nullptr;
        PrimaryPartChanged.fire();
    }

    void ModelInstance::setPrimaryPart(BasePart *part) {
        if (part == primaryPart_)
            return;
        if (part != nullptr) {
            bool inside = false;
            for (const Instance *at = part->parent(); at != nullptr; at = at->parent())
                if (at == this) {
                    inside = true;
                    break;
                }
            if (!inside)
                throw std::invalid_argument("PrimaryPart must be a BasePart inside the Model");
        }
        primaryDestroying_.disconnect();
        primaryPart_ = part;
        if (part != nullptr)
            primaryDestroying_ = part->Destroying.connect([this](Instance *) { clearPrimaryPart(); });
        PrimaryPartChanged.fire();
    }

    void ModelInstance::setWorldPivot(PFrame pivot) {
        if (!finite(pivot))
            throw std::invalid_argument("WorldPivot must be finite with a non-zero rotation");
        pivot.rotation = glm::normalize(pivot.rotation);
        const PFrame previous = worldPivot_;
        worldPivot_ = pivot;
        pivotSet_ = true;
        WorldPivotChanged.fire(worldPivot_, previous);
    }

    PFrame ModelInstance::pivot() const {
        return primaryPart_ != nullptr ? primaryPart_->worldPFrame() : worldPivot_;
    }

    std::vector<PositionalInstance *> ModelInstance::pivotRoots() const {
        std::vector<PositionalInstance *> roots;
        const auto visit = [&](const auto &self, const Instance &instance) -> void {
            for (Instance *child : instance.children()) {
                if (auto *positional = PositionalInstance::cast(child)) {
                    // Its subtree is relative to it and moves along.
                    roots.push_back(positional);
                    continue;
                }
                self(self, *child);
            }
        };
        visit(visit, *this);
        return roots;
    }

    void ModelInstance::pivotTo(PFrame target) {
        if (!finite(target))
            throw std::invalid_argument("pivot target must be finite with a non-zero rotation");
        target.rotation = glm::normalize(target.rotation);
        const PFrame current = pivot();
        // The rigid motion taking the current pivot to the target.
        const PFrame motion = compose(target, current.inverse());
        // Frames are computed before any is written so a root's move cannot
        // change a sibling's parent frame mid-way (roots never nest).
        const std::vector<PositionalInstance *> roots = pivotRoots();
        std::vector<PFrame> locals;
        locals.reserve(roots.size());
        for (const PositionalInstance *root : roots)
            locals.push_back(compose(parentFrame(*root).inverse(), compose(motion, root->worldPFrame())));
        for (std::size_t index = 0; index < roots.size(); ++index)
            roots[index]->setLocalPFrame(locals[index]);
        if (primaryPart_ == nullptr)
            setWorldPivot(target);
    }

    void ModelInstance::translateBy(const glm::vec3 offset) {
        PFrame target = pivot();
        target.position += offset;
        pivotTo(target);
    }

    void ModelInstance::moveTo(const glm::vec3 position) {
        PFrame target = pivot();
        target.position = position;
        pivotTo(target);
    }

    ModelInstance::BoundingBox ModelInstance::boundingBox() const {
        const PFrame reference = pivot();
        const PFrame toReference = reference.inverse();
        std::vector<const BasePart *> parts;
        collectParts(*this, parts);
        if (parts.empty())
            return {reference, glm::vec3{0.0f}};

        glm::vec3 low{std::numeric_limits<float>::max()};
        glm::vec3 high{std::numeric_limits<float>::lowest()};
        for (const BasePart *part : parts) {
            const LocalBounds bounds = part->localBounds();
            // The part's box corners, taken into the pivot's space.
            const PFrame toPivot = compose(toReference, part->worldPFrame());
            for (int corner = 0; corner < 8; ++corner) {
                const glm::vec3 local{
                    (corner & 1) ? bounds.max.x : bounds.min.x,
                    (corner & 2) ? bounds.max.y : bounds.min.y,
                    (corner & 4) ? bounds.max.z : bounds.min.z,
                };
                const glm::vec3 point = toPivot.transformPoint(local);
                low = glm::min(low, point);
                high = glm::max(high, point);
            }
        }
        const glm::vec3 centre = 0.5f * (low + high);
        return {compose(reference, PFrame{centre, glm::quat{1.0f, 0.0f, 0.0f, 0.0f}}), high - low};
    }
}
