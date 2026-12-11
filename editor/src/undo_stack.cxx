#include "editor/undo_stack.hxx"

#include <algorithm>

#include "engine/core/instance.hxx"
#include "engine/core/world/world.hxx"

namespace york::editor {
    InstancePath pathOf(const engine::Instance &instance) {
        InstancePath path;
        for (const engine::Instance *node = &instance; node->parent() != nullptr; node = node->parent())
            path.push_back(node->parent()->childIndex(*node));
        std::reverse(path.begin(), path.end());
        return path;
    }

    engine::Instance *resolvePath(engine::World &world, const InstancePath &path) {
        engine::Instance *node = &world;
        for (const std::size_t index : path) {
            const auto children = node->children();
            if (index >= children.size())
                return nullptr;
            node = children[index];
        }
        return node;
    }

    void UndoStack::push(UndoAction action) {
        actions_.erase(actions_.begin() + static_cast<std::ptrdiff_t>(position_), actions_.end());
        if (savedPosition_ && *savedPosition_ > position_)
            savedPosition_.reset(); // the saved state is no longer reachable
        actions_.push_back(std::move(action));
        ++position_;
        if (actions_.size() > kLimit) {
            actions_.erase(actions_.begin());
            --position_;
            if (savedPosition_) {
                if (*savedPosition_ == 0) savedPosition_.reset();
                else --*savedPosition_;
            }
        }
    }

    bool UndoStack::undo() {
        if (!canUndo())
            return false;
        --position_;
        actions_[position_].undo();
        return true;
    }

    bool UndoStack::redo() {
        if (!canRedo())
            return false;
        actions_[position_].redo();
        ++position_;
        return true;
    }

    void UndoStack::clear() {
        actions_.clear();
        position_ = 0;
        savedPosition_ = 0;
    }

    std::string UndoStack::undoLabel() const {
        return canUndo() ? actions_[position_ - 1].label : std::string{};
    }

    std::string UndoStack::redoLabel() const {
        return canRedo() ? actions_[position_].label : std::string{};
    }
}
