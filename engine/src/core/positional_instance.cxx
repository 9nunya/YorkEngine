#include "engine/core/positional_instance.hxx"

#include <cmath>
#include <cstddef>
#include <deque>
#include <stdexcept>
#include <utility>
#include <vector>

namespace york::engine {
    namespace {
        bool sameVector(const glm::vec3 &left, const glm::vec3 &right) {
            return left.x == right.x && left.y == right.y && left.z == right.z;
        }

        bool sameRotation(const glm::quat &left, const glm::quat &right) {
            const float dot = glm::dot(glm::normalize(left), glm::normalize(right));
            return std::abs(dot) >= 1.0f - 1e-6f;
        }

        struct WorldChange {
            PositionalInstance *instance{};
            PFrame oldWorld{};
        };

        // One scratch list per nested dispatch depth: a callback that writes
        // another pose gets its own frame and cannot disturb the outer list.
        struct ChangeScratch {
            std::deque<std::vector<WorldChange>> frames;  // deque: references stay valid as nesting grows
            std::size_t depth{0};
        };
        thread_local ChangeScratch changeScratch;

        class ScratchFrame {
        public:
            ScratchFrame() : index_{changeScratch.depth++} {
                if (changeScratch.frames.size() <= index_) changeScratch.frames.emplace_back();
                changeScratch.frames[index_].clear();
            }
            ~ScratchFrame() { --changeScratch.depth; }
            ScratchFrame(const ScratchFrame &) = delete;
            ScratchFrame &operator=(const ScratchFrame &) = delete;
            std::vector<WorldChange> &list() { return changeScratch.frames[index_]; }
        private:
            std::size_t index_;
        };
    }

    PositionalInstance::PositionalInstance(
        std::vector<ClassAttribute> classAttributes,
        const InstanceType instanceType,
        std::string name)
        : Instance{std::move(classAttributes), instanceType, std::move(name)} {}

    PFrame PositionalInstance::worldPFrame() const {
        for (Instance *ancestor = parent(); ancestor != nullptr; ancestor = ancestor->parent())
            if (auto *positional = cast(ancestor))
                return compose(positional->worldPFrame(), localPFrame_);
        return localPFrame_;
    }

    void PositionalInstance::setLocalPFrame(PFrame frame) {
        const glm::quat &rotation = frame.rotation;
        const float squaredLength = glm::dot(rotation, rotation);
        if (!std::isfinite(frame.position.x) || !std::isfinite(frame.position.y) ||
            !std::isfinite(frame.position.z) || !std::isfinite(rotation.w) ||
            !std::isfinite(rotation.x) || !std::isfinite(rotation.y) ||
            !std::isfinite(rotation.z) || !std::isfinite(squaredLength) || squaredLength <= 1e-12f)
            throw std::invalid_argument("invalid positional frame");
        frame.rotation = glm::normalize(frame.rotation);
        const PFrame oldLocal = localPFrame_;
        const bool positionChanged = !sameVector(oldLocal.position, frame.position);
        const bool rotationChanged = !sameRotation(oldLocal.rotation, frame.rotation);
        if (!positionChanged && !rotationChanged)
            return;

        ScratchFrame scratch;
        std::vector<WorldChange> &affected = scratch.list();
        // Parents before children, so each world frame composes from the one above it
        // instead of climbing to the root again. The physics writes every awake body
        // through here every tick.
        const PFrame oldWorld = worldPFrame();
        affected.push_back({this, oldWorld});
        const auto gather = [&affected](const auto &self, const Instance &node, const PFrame &world) -> void {
            eachChild(node, [&](Instance &child) {
                if (auto *positional = cast(&child)) {
                    const PFrame childWorld = compose(world, positional->localPFrame_);
                    affected.push_back({positional, childWorld});
                    self(self, child, childWorld);
                } else
                    self(self, child, world);
            });
        };
        gather(gather, *this, oldWorld);

        localPFrame_ = frame;
        if (positionChanged)
            PositionChanged.fire(frame.position, oldLocal.position);
        if (rotationChanged)
            RotationChanged.fire(frame.rotation, oldLocal.rotation);
        PFrameChanged.fire(frame, oldLocal);

        for (const WorldChange &change : affected)
            change.instance->WorldPFrameChanged.fire(
                change.instance->worldPFrame(), change.oldWorld);
    }

    void PositionalInstance::setPosition(const glm::vec3 position) {
        PFrame next = localPFrame_;
        next.position = position;
        setLocalPFrame(next);
    }

    void PositionalInstance::setRotation(const glm::quat rotation) {
        PFrame next = localPFrame_;
        next.rotation = rotation;
        setLocalPFrame(next);
    }
}
