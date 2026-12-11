#ifndef YORK_EDITOR_UNDO_STACK_HXX
#define YORK_EDITOR_UNDO_STACK_HXX

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace york::engine {
    class Instance;
    class World;
}

namespace york::editor {
    // An Instance's position as child indices from the World. Undo records
    // paths, not pointers: Stop rebuilds the World from a snapshot, and the
    // same tree structure gives the same paths, so history survives Play.
    using InstancePath = std::vector<std::size_t>;

    [[nodiscard]] InstancePath pathOf(const engine::Instance &instance);
    [[nodiscard]] engine::Instance *resolvePath(engine::World &world, const InstancePath &path);

    struct UndoAction {
        std::string label;
        std::function<void()> undo;
        std::function<void()> redo;
    };

    // Linear history (E1 minimum: property edit, create/delete, reparent).
    // The scene is dirty whenever the position differs from the last save.
    class UndoStack {
    public:
        // Records an action that has already been applied.
        void push(UndoAction action);
        bool undo();
        bool redo();
        void clear();

        [[nodiscard]] bool canUndo() const noexcept { return position_ > 0; }
        [[nodiscard]] bool canRedo() const noexcept { return position_ < actions_.size(); }
        [[nodiscard]] std::string undoLabel() const;
        [[nodiscard]] std::string redoLabel() const;

        void markSaved() noexcept { savedPosition_ = position_; }
        // Something changed that undo cannot restore (e.g. a reload).
        void markUnsaved() noexcept { savedPosition_.reset(); }
        [[nodiscard]] bool dirty() const noexcept { return savedPosition_ != position_; }

    private:
        static constexpr std::size_t kLimit = 512;
        std::vector<UndoAction> actions_;
        std::size_t position_{};
        std::optional<std::size_t> savedPosition_{0};
    };
}

#endif // YORK_EDITOR_UNDO_STACK_HXX
