#include <chrono>
#include <cmath>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

#include <glm/gtc/quaternion.hpp>

#include "engine/core/model_instance.hxx"
#include "engine/core/world/world.hxx"
#include "engine/reflection/reflection.hxx"
#include "engine/render/part_instance.hxx"
#include "engine/scripting/luau_runtime.hxx"

namespace {
    using namespace york::engine;

    void check(const bool condition, const std::string &message) {
        if (!condition)
            throw std::runtime_error(message);
    }
    bool near(const float a, const float b) { return std::abs(a - b) <= 1.0e-4f; }
    bool near(const glm::vec3 &a, const glm::vec3 &b) { return near(a.x, b.x) && near(a.y, b.y) && near(a.z, b.z); }
    bool near(const glm::quat &a, const glm::quat &b) { return std::abs(std::abs(glm::dot(a, b)) - 1.0f) <= 1.0e-4f; }
    std::string str(const glm::vec3 &v) {
        return "(" + std::to_string(v.x) + ", " + std::to_string(v.y) + ", " + std::to_string(v.z) + ")";
    }

    Part &addPart(Instance &parent, const glm::vec3 position, const glm::vec3 size, std::string name,
                  const Part::Shape shape = Part::Shape::Box) {
        auto part = std::make_unique<Part>(shape, size, std::move(name));
        part->setPosition(position);
        return static_cast<Part &>(parent.addChild(std::move(part)));
    }

    void testPivotAndBounds() {
        World world;
        auto &model = static_cast<ModelInstance &>(world.addChild(std::make_unique<ModelInstance>()));
        check(near(model.pivot().position, glm::vec3{0.0f}), "an empty Model pivots at the origin");
        // Parts are positioned before parenting, so the first one sets the pivot.
        auto left = std::make_unique<Part>(Part::Shape::Box, glm::vec3{2, 2, 2}, "Left");
        left->setPosition({-3, 1, 0});
        model.addChild(std::move(left));
        check(near(model.worldPivot().position, {-3, 1, 0}), "the first part puts the pivot at its centre");
        auto &right = addPart(model, {3, 1, 0}, {2, 2, 2}, "Right");
        check(near(model.worldPivot().position, {-3, 1, 0}), "later parts leave the pivot alone");

        // A nested folder with an attached child part: the child is
        // relative to its parent part and must follow it, not move twice.
        auto &folder = model.addChild(std::make_unique<Instance>(std::vector<ClassAttribute>{}, InstanceType::Nothing, "Folder"));
        auto &arm = addPart(folder, {0, 5, 0}, {1, 1, 1}, "Arm");
        auto &hand = addPart(arm, {0, 1, 0}, {1, 1, 1}, "Hand");
        auto &outside = addPart(world, {10, 0, 0}, {1, 1, 1}, "Outside");
        check(model.pivotRoots().size() == 3, "pivot roots are top-level positional instances only");

        auto box = model.boundingBox();
        check(near(box.size, {8, 6.5f, 2}), "bounding box size, got " + str(box.size));
        check(near(box.frame.position, {0, 3.25f, 0}), "bounding box centre, got " + str(box.frame.position));

        // Capsules extend a radius past each end of their segment.
        auto &capsule = addPart(model, {0, -2, 0}, {1, 2, 1}, "Capsule", Part::Shape::Capsule);
        box = model.boundingBox();
        check(near(box.size.y, 10.0f), "capsule caps count toward bounds, got " + str(box.size));
        capsule.destroy();

        // Turn a quarter about Y around a new pivot location.
        const glm::quat quarter = glm::angleAxis(glm::half_pi<float>(), glm::vec3{0, 1, 0});
        model.pivotTo(PFrame{{0, 0, 10}, quarter});
        check(near(model.pivot().position, {0, 0, 10}) && near(model.pivot().rotation, quarter), "pivot lands on target");
        // Right was 6 m along +X from the pivot; a quarter turn about Y sends +X to -Z.
        check(near(right.worldPFrame().position, {0, 0, 4}), "a part moves rigidly with the pivot, got " +
                                                                 str(right.worldPFrame().position));
        check(near(hand.worldPFrame().position - arm.worldPFrame().position, glm::vec3{0, 1, 0}),
              "a nested part keeps its offset (moved once, through its parent)");
        check(near(outside.worldPFrame().position, {10, 0, 0}), "parts outside the Model do not move");

        // Bounds are measured in the pivot's orientation, so turning the
        // Model leaves its size unchanged.
        const auto turned = model.boundingBox();
        check(near(turned.size, {8, 6.5f, 2}), "bounding box follows the pivot orientation, got " + str(turned.size));

        model.translateBy({0, 2, 0});
        check(near(model.pivot().position, {0, 2, 10}), "TranslateBy moves the pivot");
        model.moveTo({1, 1, 1});
        check(near(model.pivot().position, {1, 1, 1}) && near(model.pivot().rotation, quarter),
              "MoveTo keeps the orientation");
    }

    void testPrimaryPart() {
        World world;
        auto &model = static_cast<ModelInstance &>(world.addChild(std::make_unique<ModelInstance>()));
        auto &body = addPart(model, {0, 0, 0}, {1, 1, 1}, "Body");
        auto &head = addPart(model, {0, 2, 0}, {1, 1, 1}, "Head");
        auto &stranger = addPart(world, {0, 0, 0}, {1, 1, 1}, "Stranger");
        bool rejected = false;
        try { model.setPrimaryPart(&stranger); } catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "a part outside the Model cannot be its PrimaryPart");

        model.setPrimaryPart(&head);
        model.pivotTo(PFrame{{5, 5, 5}, glm::quat{1, 0, 0, 0}});
        check(near(head.worldPFrame().position, {5, 5, 5}), "with a PrimaryPart, that part lands on the target");
        check(near(body.worldPFrame().position, {5, 3, 5}), "the rest keeps its offset from the PrimaryPart");

        // Reparenting the PrimaryPart out of the Model clears it; the pivot
        // stays where the part was.
        world.reparentChild(head);
        check(model.primaryPart() == nullptr, "a PrimaryPart that leaves the Model is cleared");
        check(near(model.pivot().position, {5, 5, 5}), "the pivot stays where the PrimaryPart was");

        model.reparentChild(head);
        model.setPrimaryPart(&head);
        head.destroy();
        check(model.primaryPart() == nullptr, "a destroyed PrimaryPart is cleared");
    }

    void testReflection() {
        const auto model = reflection::Registry::instance().create("Model");
        check(dynamic_cast<ModelInstance *>(model.get()) != nullptr, "Model is creatable by class name");
        for (const char *name : {"PrimaryPart", "PivotPosition", "PivotOrientation"})
            check(reflection::Registry::instance().property(*model, name) != nullptr,
                  std::string{"Model property "} + name);
    }

    void testLuau() {
        World world;
        LuauRuntime runtime{world, std::chrono::milliseconds{500}};
        const std::string result = runtime.execute(R"(
            local model = Instance.new("Model")
            model.Name = "Crate"
            model.Parent = game.World
            local a = Instance.new("Part")
            a.Size = Vector3.new(2, 2, 2)
            a.Position = Vector3.new(-1, 0, 0)
            a.Parent = model
            local b = Instance.new("Part")
            b.Size = Vector3.new(2, 2, 2)
            b.Position = Vector3.new(1, 0, 0)
            b.Parent = model
            assert(model.PrimaryPart == nil)
            local frame, size = model:GetBoundingBox()
            assert(size == Vector3.new(4, 2, 2), tostring(size))
            assert(model:GetExtentsSize() == size)
            model:PivotTo(PFrame.new(Vector3.new(0, 10, 0)))
            assert(model:GetPivot().Position == Vector3.new(0, 10, 0), tostring(model:GetPivot().Position))
            assert(a.Position.Y == 10 and b.Position.Y == 10)
            model:TranslateBy(Vector3.new(0, 0, 3))
            assert(a.Position.Z == 3)
            model.PrimaryPart = b
            assert(model.PrimaryPart == b)
            model:MoveTo(Vector3.new(0, 0, 0))
            assert(b.Position == Vector3.new(0, 0, 0), tostring(b.Position))
            assert(not pcall(function() model.PrimaryPart = Instance.new("Part") end))
            model.PrimaryPart = nil
            -- Any positional Instance has a pivot too.
            b:PivotTo(PFrame.new(Vector3.new(7, 0, 0)))
            assert(b:GetPivot().Position == Vector3.new(7, 0, 0))
            local folder = Instance.new("Folder")
            assert(folder.Name == "Folder")
        )", "model.luau");
        check(result.empty(), "Luau: " + result);
    }
}

int main() {
    try {
        testPivotAndBounds();
        testPrimaryPart();
        testReflection();
        testLuau();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cout << "model ok\n";
    return 0;
}
