#include "engine/core/instance.hxx"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace york::engine {
    Instance::Instance(
        std::vector<ClassAttribute> classAttributes,
        const InstanceType instanceType,
        std::string name)
        : name_{std::move(name)},
          classAttributes_{std::move(classAttributes)},
          instanceType_{instanceType} {
        std::ranges::sort(classAttributes_);
        classAttributes_.erase(
            std::unique(classAttributes_.begin(), classAttributes_.end()),
            classAttributes_.end());
    }

    Instance::~Instance() {
        if (!destroyed_) {
            try {
                destroy();
            } catch (...) {
                // Destructors cannot report listener failures. Explicit destroy()
                // remains available when the caller needs to observe them.
            }
        }
    }

    std::vector<Instance *> Instance::children() const {
        std::vector<Instance *> result;
        result.reserve(children_.size());
        for (const auto &child : children_)
            result.push_back(child.get());
        return result;
    }

    std::vector<Instance *> Instance::descendants() const {
        std::vector<Instance *> result;
        for (const auto &child : children_) {
            result.push_back(child.get());
            const auto nested = child->descendants();
            result.insert(result.end(), nested.begin(), nested.end());
        }
        return result;
    }

    std::vector<Instance *> Instance::childrenWhichAreA(
        const ClassAttribute attribute) const {
        std::vector<Instance *> result;
        for (const auto &child : children_)
            if (child->hasClassAttribute(attribute))
                result.push_back(child.get());
        return result;
    }

    std::vector<Instance *> Instance::descendantsWhichAreA(
        const ClassAttribute attribute) const {
        std::vector<Instance *> result;
        for (const auto &descendant : descendants())
            if (descendant->hasClassAttribute(attribute))
                result.push_back(descendant);
        return result;
    }

    bool Instance::hasClassAttribute(const ClassAttribute attribute) const noexcept {
        return std::ranges::find(classAttributes_, attribute) != classAttributes_.end();
    }

    void Instance::addClassAttribute(const ClassAttribute attribute) {
        if (hasClassAttribute(attribute))
            return;
        if (attribute == ClassAttribute::Service && instanceType_ != InstanceType::Service)
            throw std::logic_error("only Service Instances may have the Service attribute");
        classAttributes_.push_back(attribute);
        std::ranges::sort(classAttributes_);
        ClassAttributeChanged.fire(attribute, true);
    }

    void Instance::removeClassAttribute(const ClassAttribute attribute) {
        if (attribute == ClassAttribute::Service && instanceType_ == InstanceType::Service)
            throw std::logic_error("the Service attribute is permanent on Service Instances");
        const auto found = std::ranges::find(classAttributes_, attribute);
        if (found == classAttributes_.end())
            return;
        classAttributes_.erase(found);
        ClassAttributeChanged.fire(attribute, false);
    }

    Instance &Instance::addChild(std::unique_ptr<Instance> child) {
        if (!child)
            throw std::invalid_argument("cannot add a null Instance");
        if (child.get() == this || child->isAncestorOf(*this))
            throw std::logic_error("adding this child would create an Instance cycle");
        if (child->parent_ != nullptr)
            throw std::logic_error("Instance already has a parent; use reparentChild()");
        if (hasClassAttribute(ClassAttribute::Service))
            throw std::logic_error("Service Instances must remain parentless");
        if (child->hasClassAttribute(ClassAttribute::Service))
            throw std::logic_error("Service Instances must remain parentless");
        if (destroying_ || destroyed_ || child->destroying_ || child->destroyed_)
            throw std::logic_error("cannot parent an Instance while it is being destroyed");

        children_.reserve(children_.size() + 1);
        Instance *added = child.get();
        added->parent_ = this;
        children_.push_back(std::move(child));
        added->AncestryChanged.fire(this, nullptr);
        ChildAdded.fire(added);
        emitDescendantEvent(true, *added);
        return *added;
    }

    void Instance::moveChild(Instance &child, const std::size_t index) {
        const auto found = std::ranges::find_if(children_, [&child](const auto &entry) {
            return entry.get() == &child;
        });
        if (found == children_.end())
            throw std::logic_error("moveChild: not a child of this Instance");
        auto ownership = std::move(*found);
        children_.erase(found);
        const std::size_t target = std::min(index, children_.size());
        children_.insert(children_.begin() + static_cast<std::ptrdiff_t>(target), std::move(ownership));
    }

    std::size_t Instance::childIndex(const Instance &child) const {
        for (std::size_t i = 0; i < children_.size(); ++i)
            if (children_[i].get() == &child)
                return i;
        throw std::logic_error("childIndex: not a child of this Instance");
    }

    void Instance::reparentChild(Instance &child) {
        if (&child == this || child.isAncestorOf(*this))
            throw std::logic_error("reparenting this Instance would create a cycle");
        if (child.parent_ == this)
            return;
        if (child.parent_ == nullptr)
            throw std::logic_error("cannot reparent an Instance without an owning parent");
        if (child.hasClassAttribute(ClassAttribute::Service))
            throw std::logic_error("Service Instances must remain parentless");
        if (hasClassAttribute(ClassAttribute::Service))
            throw std::logic_error("Service Instances must remain parentless");
        if (destroying_ || destroyed_ || child.destroying_ || child.destroyed_)
            throw std::logic_error("cannot reparent an Instance while it is being destroyed");

        Instance *oldParent = child.parent_;
        const auto found = std::ranges::find_if(oldParent->children_, [&child](const auto &entry) {
            return entry.get() == &child;
        });
        if (found == oldParent->children_.end())
            throw std::logic_error("Instance parent link does not own the child");
        children_.reserve(children_.size() + 1);

        for (Instance *ancestor = oldParent; ancestor != nullptr; ancestor = ancestor->parent_)
            ancestor->DescendantReparenting.fire(&child, this);
        oldParent->emitDescendantEvent(false, child);
        auto ownership = std::move(*found);
        oldParent->children_.erase(found);
        child.parent_ = this;
        children_.push_back(std::move(ownership));

        oldParent->ChildRemoved.fire(&child);
        ChildAdded.fire(&child);
        child.AncestryChanged.fire(this, oldParent);
        emitDescendantEvent(true, child);
    }

    std::unique_ptr<Instance> Instance::removeChild(Instance &child) {
        if (child.destroying_)
            throw std::logic_error("cannot detach an Instance while it is destroying");
        return removeChildImpl(child);
    }

    std::unique_ptr<Instance> Instance::removeChildImpl(Instance &child) {
        const auto found = std::ranges::find_if(children_, [&child](const auto &entry) {
            return entry.get() == &child;
        });
        if (found == children_.end())
            throw std::invalid_argument("Instance is not a child of this parent");

        emitDescendantEvent(false, child);
        auto ownership = std::move(*found);
        children_.erase(found);
        child.parent_ = nullptr;
        ChildRemoved.fire(&child);
        child.AncestryChanged.fire(nullptr, this);
        return ownership;
    }

    void Instance::clearChildren() {
        while (!children_.empty())
            children_.back()->destroy();
    }

    void Instance::destroy() {
        if (destroying_ || destroyed_)
            return;

        destroying_ = true;
        Destroying.fire(this);

        // Keep a child alive until this call finishes after transferring its
        // ownership out of the parent's vector.
        std::unique_ptr<Instance> keepAlive;
        if (parent_ != nullptr)
            keepAlive = parent_->removeChildImpl(*this);

        clearChildren();
        destroying_ = false;
        destroyed_ = true;
    }

    void Instance::setName(std::string name) {
        if (name_ == name)
            return;
        std::string oldName = std::move(name_);
        name_ = std::move(name);
        NameChanged.fire(name_, std::move(oldName));
    }

    bool Instance::isAncestorOf(const Instance &candidate) const noexcept {
        for (const Instance *ancestor = candidate.parent_; ancestor != nullptr;
             ancestor = ancestor->parent_)
            if (ancestor == this)
                return true;
        return false;
    }

    void Instance::collectDescendantPairs(
        Instance &node,
        std::vector<std::pair<Instance *, Instance *>> &pairs) {
        for (const auto &child : node.children_) {
            pairs.emplace_back(&node, child.get());
            collectDescendantPairs(*child, pairs);
        }
    }

    void Instance::emitDescendantEvent(const bool added, Instance &subtreeRoot) {
        std::vector<std::pair<Instance *, Instance *>> pairs;
        pairs.emplace_back(this, &subtreeRoot);
        collectDescendantPairs(subtreeRoot, pairs);

        for (Instance *ancestor = this; ancestor != nullptr; ancestor = ancestor->parent_)
            for (const auto &[parent, descendant] : pairs) {
                if (added)
                    ancestor->DescendantAdded.fire(parent, descendant);
                else
                    ancestor->DescendantRemoving.fire(parent, descendant);
            }
    }
}
