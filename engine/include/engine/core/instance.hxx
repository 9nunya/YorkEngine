#ifndef YORK_ENGINE_INSTANCE_HXX
#define YORK_ENGINE_INSTANCE_HXX

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "engine/core/event.hxx"

namespace york::engine {
    class Instance;

    enum class ClassAttribute : std::uint8_t {
        Renderable,
        Service,
        PhysicalObject,
        Asset,
    };

    enum class InstanceType : std::uint8_t {
        BasePart,
        Part,
        MeshPart,
        Observer,
        Camera,
        Light,
        Sound,
        Model,
        World,
        Service,
        Nothing,
    };

    // Instance owns its children. Parent links are non-owning, so the tree has
    // exactly one owner for every Instance and no ancestor ownership cycles.
    class Instance {
    public:
        explicit Instance(
            std::vector<ClassAttribute> classAttributes = {},
            InstanceType instanceType = InstanceType::Nothing,
            std::string name = {});
        virtual ~Instance();

        Instance(const Instance &) = delete;
        Instance &operator=(const Instance &) = delete;
        Instance(Instance &&) = delete;
        Instance &operator=(Instance &&) = delete;

        [[nodiscard]] const std::vector<ClassAttribute> &classAttributes() const noexcept
            { return classAttributes_; }
        [[nodiscard]] std::vector<Instance *> children() const;
        [[nodiscard]] std::vector<Instance *> descendants() const;
        [[nodiscard]] std::vector<Instance *> childrenWhichAreA(ClassAttribute attribute) const;
        [[nodiscard]] std::vector<Instance *> descendantsWhichAreA(ClassAttribute attribute) const;
        [[nodiscard]] InstanceType instanceType() const noexcept { return instanceType_; }
        [[nodiscard]] Instance *parent() const noexcept { return parent_; }
        [[nodiscard]] const std::string &name() const noexcept { return name_; }
        [[nodiscard]] bool isDestroyed() const noexcept { return destroyed_; }
        [[nodiscard]] bool isDestroying() const noexcept { return destroying_; }

        [[nodiscard]] bool hasClassAttribute(ClassAttribute attribute) const noexcept;
        void addClassAttribute(ClassAttribute attribute);
        void removeClassAttribute(ClassAttribute attribute);

        Instance &addChild(std::unique_ptr<Instance> child);
        // Moves an existing child directly from its old parent, firing one
        // AncestryChanged event with the old and new parents.
        void reparentChild(Instance &child);
        // Moves an existing child to `index` among its siblings (clamped).
        // Order is authored data (Explorer order, scene files); no events fire
        // because nothing about ancestry changes.
        void moveChild(Instance &child, std::size_t index);
        [[nodiscard]] std::size_t childIndex(const Instance &child) const;
        // Detaches and returns ownership without destroying the child.
        [[nodiscard]] std::unique_ptr<Instance> removeChild(Instance &child);
        void clearChildren();
        void destroy();
        void setName(std::string name);

        // Events are synchronous. A Connection stays live until disconnect() is
        // called or the owning Instance is destroyed.
        Event<Instance *, Instance *> AncestryChanged;
        Event<Instance *> ChildAdded;
        Event<Instance *> ChildRemoved;
        Event<Instance *, Instance *> DescendantAdded;
        Event<Instance *, Instance *> DescendantRemoving;
        // Fired on old ancestors before reparenting a subtree, with the subtree root
        // and its new parent. Observers can distinguish a move from a removal.
        Event<Instance *, Instance *> DescendantReparenting;
        Event<std::string, std::string> NameChanged;
        Event<Instance *> Destroying;
        Event<ClassAttribute, bool> ClassAttributeChanged;

    protected:
        // The children in place, for paths too hot to copy the list. `visit` must not
        // add or remove any.
        template <typename Visit>
        static void eachChild(const Instance &of, Visit &&visit) {
            for (const auto &child : of.children_) visit(*child);
        }

    private:
        [[nodiscard]] bool isAncestorOf(const Instance &candidate) const noexcept;
        [[nodiscard]] std::unique_ptr<Instance> removeChildImpl(Instance &child);
        void emitDescendantEvent(bool added, Instance &subtreeRoot);
        void collectDescendantPairs(
            Instance &node,
            std::vector<std::pair<Instance *, Instance *>> &pairs);

        Instance *parent_{};
        std::string name_;
        std::vector<ClassAttribute> classAttributes_;
        InstanceType instanceType_{InstanceType::Nothing};
        std::vector<std::unique_ptr<Instance>> children_;
        bool destroying_{};
        bool destroyed_{};
    };
}

#endif // YORK_ENGINE_INSTANCE_HXX
