#include <cmath>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

#include "engine/core/world/world.hxx"
#include "engine/physics/instances/attachment.hxx"
#include "engine/physics/instances/constraints/hinge_constraint.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/reflection/reflection.hxx"
#include "engine/render/camera_instance.hxx"
#include "engine/render/landscape_instances.hxx"
#include "engine/render/environment.hxx"
#include "engine/render/effect_instances.hxx"
#include "engine/render/light_instance.hxx"
#include "engine/render/mesh_part_instance.hxx"
#include "engine/render/part_instance.hxx"
#include "engine/scene/scene_document.hxx"
#include "engine/ui/gui_object.hxx"
#include "engine/ui/ui_service.hxx"

namespace {
    namespace fs = std::filesystem;
    using namespace york::engine;
    using reflection::PropertyValue;
    using reflection::Registry;

    void check(const bool condition, const std::string &message) {
        if (!condition)
            throw std::runtime_error(message);
    }

    template <typename Fn>
    bool throws(Fn &&fn) {
        try {
            fn();
        } catch (const std::exception &) {
            return true;
        }
        return false;
    }

    void set(Instance &instance, const std::string_view name, PropertyValue value,
             const reflection::PropertyContext &context) {
        const auto *info = Registry::instance().property(instance, name);
        check(info != nullptr, "missing property " + std::string{name});
        info->set(instance, value, context);
    }

    PropertyValue get(const Instance &instance, const std::string_view name,
                      const reflection::PropertyContext &context) {
        const auto *info = Registry::instance().property(instance, name);
        check(info != nullptr, "missing property " + std::string{name});
        const auto value = info->get(instance, context);
        check(value.has_value(), "property has no value: " + std::string{name});
        return *value;
    }

    // Builds a small authored scene: a dynamic part hinged to an anchored
    // base through two attachments, a folder, a light and a mesh part.
    void populate(World &world, const reflection::PropertyContext &context) {
        auto &base = static_cast<Part &>(world.addChild(Registry::instance().create("Part")));
        set(base, "Name", std::string{"Base"}, context);
        set(base, "Size", glm::vec3{4.0f, 0.5f, 4.0f}, context);
        set(base, "Color", glm::vec3{0.25f, 0.5f, 0.75f}, context);
        auto &arm = static_cast<Part &>(world.addChild(Registry::instance().create("Part")));
        set(arm, "Name", std::string{"Arm"}, context);
        set(arm, "BodyMode", std::string{"Dynamic"}, context);
        set(arm, "Position", glm::vec3{1.0f, 2.0f, -3.5f}, context);
        set(arm, "Orientation", glm::angleAxis(glm::radians(30.0f), glm::vec3{0.0f, 1.0f, 0.0f}), context);
        set(arm, "Shape", std::string{"Capsule"}, context);
        set(arm, "Mass", 2.5, context);

        auto &a = base.addChild(Registry::instance().create("Attachment"));
        set(a, "Position", glm::vec3{0.0f, 0.25f, 0.0f}, context);
        auto &b = arm.addChild(Registry::instance().create("Attachment"));
        set(b, "Position", glm::vec3{0.0f, -1.0f, 0.0f}, context);
        // The hinge sits *before* its attachments in document order when
        // saved under the folder, which exercises forward references.
        auto &folder = world.addChild(Registry::instance().create("Instance"));
        set(folder, "Name", std::string{"Joints"}, context);
        auto &hinge = folder.addChild(Registry::instance().create("HingeConstraint"));
        set(hinge, "AttachmentA", &a, context);
        set(hinge, "AttachmentB", &b, context);
        set(hinge, "LimitsEnabled", true, context);
        set(hinge, "LowerAngle", -45.0, context);
        set(hinge, "UpperAngle", 60.0, context);

        auto &light = world.addChild(Registry::instance().create("Light"));
        set(light, "LightType", std::string{"Spot"}, context);
        set(light, "Intensity", 3.0, context);
        set(light, "OuterConeAngle", 40.0, context);

        auto &mesh = world.addChild(Registry::instance().create("MeshPart"));
        set(mesh, "MeshAsset", std::string{"00000000-0000-4000-8000-00000000abcd"}, context);
        set(world, "Gravity", glm::vec3{0.0f, -3.7f, 0.0f}, context);
    }
}

int main() {
    try {
        // ---- reflection --------------------------------------------------
        World world;
        physics::Simulation simulation{world};
        int resolveCalls = 0;
        const reflection::PropertyContext context{
            .simulation = &simulation,
            .resolveMesh = [&](std::string_view) -> std::optional<york::render::MeshId> {
                ++resolveCalls;
                return york::render::MeshId{42};
            },
        };

        Part probe;
        check(Registry::instance().className(probe) == "Part", "Part class name");
        check(Registry::instance().property(probe, "Name") != nullptr, "inherited Instance property");
        check(Registry::instance().property(probe, "Mass") != nullptr, "inherited physical property");
        check(throws([&] { set(probe, "Size", glm::vec3{0.0f, 1.0f, 1.0f}, context); }),
              "zero size must be rejected");
        check(throws([&] { set(probe, "Shape", std::string{"Torus"}, context); }), "unknown shape rejected");
        check(throws([&] { set(probe, "Name", std::string{}, context); }), "empty name rejected");
        check(throws([&] { set(probe, "Mass", -1.0, context); }), "negative mass rejected");
        check(throws([&] { set(probe, "Mass", std::nan(""), context); }), "NaN mass rejected");
        check(std::get<glm::vec3>(get(probe, "Size", context)) == glm::vec3{1.0f}, "rejected edit left Size");

        // Angles round-trip in degrees through the radian setters.
        HingeConstraint angleProbe;
        set(angleProbe, "UpperAngle", 75.0, context);
        check(std::abs(std::get<double>(get(angleProbe, "UpperAngle", context)) - 75.0) < 1.0e-4,
              "hinge angle should read back in degrees");
        check(!Registry::instance().creatableClasses().empty(), "insert menu needs classes");

        // ---- scene round trip ----------------------------------------------
        populate(world, context);
        check(resolveCalls == 1, "MeshAsset should resolve through the context");
        const std::string saved = scene::serialize(world, context, {});

        World reloaded;
        physics::Simulation reloadedSimulation{reloaded};
        const reflection::PropertyContext reloadedContext{.simulation = &reloadedSimulation};
        auto parsed = scene::parse(saved, reloadedContext);
        check(parsed.warnings.empty(), "a fresh save should load without warnings");
        scene::replaceWorldContent(reloaded, std::move(parsed), reloadedContext, {});
        const std::string resaved = scene::serialize(reloaded, reloadedContext, {});
        if (resaved != saved) {
            std::cerr << "--- saved\n" << saved << "\n--- resaved\n" << resaved << '\n';
            throw std::runtime_error("scene did not round-trip byte for byte");
        }
        check(reloadedSimulation.gravity().y == -3.7f, "world gravity restored");

        // References point at the reloaded attachments, not at nothing.
        const auto children = reloaded.children();
        check(children.size() == 5, "five root instances expected");
        auto *hinge = dynamic_cast<HingeConstraint *>(children[2]->children().at(0));
        check(hinge != nullptr && hinge->attachmentA() != nullptr && hinge->attachmentB() != nullptr,
              "hinge attachments resolved");
        check(hinge->attachmentA()->parent() == children[0], "AttachmentA belongs to Base");
        check(hinge->attachmentB()->parent() == children[1], "AttachmentB belongs to Arm");
        auto *mesh = dynamic_cast<MeshPartInstance *>(children[4]);
        check(mesh != nullptr && mesh->meshAsset() == "00000000-0000-4000-8000-00000000abcd",
              "unresolved mesh asset ID kept");

        // Basic UI trees keep their classes, layout, authored style and content.
        World uiWorld;
        Instance &screen = uiWorld.addChild(Registry::instance().create("ScreenGui"));
        Instance &label = screen.addChild(Registry::instance().create("TextLabel"));
        set(label, "Position", glm::vec4{0.5f, 10.0f, 0.25f, 20.0f}, {});
        set(label, "Size", glm::vec4{0.0f, 120.0f, 0.0f, 40.0f}, {});
        set(label, "Text", std::string{"Hello"}, {});
        set(label, "TextColor3", glm::vec3{1.0f, 0.5f, 0.0f}, {});
        set(label, "BackgroundColor3", glm::vec3{0.2f, 0.3f, 0.4f}, {});
        set(label, "TextSize", 24.0, {});
        set(label, "Font", std::string{"my-font"}, {});
        Instance &image = screen.addChild(Registry::instance().create("ImageLabel"));
        set(image, "Image", std::string{"asset-id"}, {});
        const std::string uiSaved = scene::serialize(uiWorld, {}, {});
        World uiReloaded;
        auto uiParsed = scene::parse(uiSaved, {});
        check(uiParsed.warnings.empty(), "UI scene loads without warnings");
        scene::replaceWorldContent(uiReloaded, std::move(uiParsed), {}, {});
        check(scene::serialize(uiReloaded, {}, {}) == uiSaved, "UI scene round-trips");
        auto *reloadedLabel = dynamic_cast<TextLabel *>(uiReloaded.children().front()->children().front());
        check(reloadedLabel && reloadedLabel->text() == "Hello" &&
              reloadedLabel->position() == ui::UDim2{{0.5f, 10.0f}, {0.25f, 20.0f}} &&
              reloadedLabel->textColor3() == glm::vec3{1.0f, 0.5f, 0.0f} &&
              reloadedLabel->backgroundColor3() == glm::vec3{0.2f, 0.3f, 0.4f} &&
              reloadedLabel->textSize() == 24.0f && reloadedLabel->font() == "my-font",
              "UI content, layout and appearance restored");
        UiService uiService{uiReloaded};
        uiService.setSurface({800.0f, 600.0f}, 1.0f);
        uiService.layout();
        check(reloadedLabel->absolutePosition() == glm::vec2{410.0f, 170.0f}, "reloaded UI lays out for preview");
        check(!uiService.buildDrawData().empty(), "reloaded UI produces preview draw data");
        check(uiService.pickForEditing({420.0f, 180.0f}) == reloadedLabel,
              "editor can pick an inactive UI object");
        auto &overlap = static_cast<Frame &>(uiReloaded.children().front()->addChild(Registry::instance().create("Frame")));
        overlap.setPosition(ui::UDim2::fromOffset(410.0f, 170.0f));
        overlap.setSize(ui::UDim2::fromOffset(80.0f, 30.0f));
        uiService.layout();
        check(uiService.pickForEditing({420.0f, 180.0f}) == &overlap, "editor picks topmost UI object");
        overlap.setClipsDescendants(true);
        auto &child = static_cast<Frame &>(overlap.addChild(Registry::instance().create("Frame")));
        child.setPosition(ui::UDim2::fromOffset(75.0f, 0.0f));
        child.setSize(ui::UDim2::fromOffset(40.0f, 20.0f));
        uiService.layout();
        check(uiService.pickForEditing({488.0f, 175.0f}) == &child &&
              uiService.pickForEditing({495.0f, 175.0f}) == reloadedLabel,
              "editor picks children only within ancestor clipping");
        overlap.setVisible(false);
        uiService.layout();
        check(!uiService.isDrawnForEditing(overlap) && !uiService.isDrawnForEditing(child) &&
              uiService.pickForEditing({420.0f, 180.0f}) == reloadedLabel,
              "hidden UI is neither outlined nor picked");
        static_cast<ScreenGui *>(uiReloaded.children().front())->setEnabled(false);
        uiService.layout();
        check(!uiService.isDrawnForEditing(*reloadedLabel) && uiService.pickForEditing({420.0f, 180.0f}) == nullptr,
              "disabled screen UI is neither outlined nor picked");

        // Terrain and environment edits survive save/reopen and feed the renderer.
        World authoredWorld;
        auto &terrain = authoredWorld.addChild(Registry::instance().create("Terrain"));
        set(terrain, "Resolution", 65.0, {});
        set(terrain, "Height", 85.0, {});
        auto &sculptedTerrain = static_cast<TerrainInstance &>(terrain);
        check(sculptedTerrain.sculpt({0, 0}, 100.0f, 12.0f), "terrain brush edits scene");
        const float sculptedHeight = sculptedTerrain.heightAt(0, 0);
        // A trail of wear and a hand-placed tree ride along with the terrain.
        sculptedTerrain.setWearPaint({{65U * 32U + 32U, 1.0f}, {65U * 32U + 33U, 0.5f}});
        const float paintedWear = sculptedTerrain.wearAt(0, 0);
        auto &grove = terrain.addChild(Registry::instance().create("Forest"));
        static_cast<ForestInstance &>(grove).setHandPlacedTrees({{.position = {3.5f, 0.0f, -2.25f}, .yaw = 1.25f,
                                                                  .scale = 1.5f, .variant = 7U}});
        auto &authoredSky = authoredWorld.addChild(Registry::instance().create("Sky"));
        set(authoredSky, "ClockTime", 18.0, {});
        auto &air = authoredWorld.addChild(Registry::instance().create("Atmosphere"));
        set(air, "FogDensity", 0.02, {});
        auto &effect = authoredWorld.addChild(Registry::instance().create("BloomEffect"));
        set(effect, "Intensity", 0.4, {});
        const auto authoredScene = scene::serialize(authoredWorld, {}, {});
        World authoredReloaded;
        auto authoredParsed = scene::parse(authoredScene, {});
        check(authoredParsed.warnings.empty(), "world tools scene has no load warnings");
        scene::replaceWorldContent(authoredReloaded, std::move(authoredParsed), {}, {});
        check(scene::serialize(authoredReloaded, {}, {}) == authoredScene, "world tools scene round-trips");
        auto *restoredTerrain = dynamic_cast<TerrainInstance *>(authoredReloaded.children()[0]);
        check(restoredTerrain && restoredTerrain->height() == 85.0f && restoredTerrain->resolution() == 65 &&
              std::abs(restoredTerrain->heightAt(0, 0) - sculptedHeight) < 1.0e-4f,
              "terrain shape and sculpt restored");
        check(restoredTerrain && restoredTerrain->wearPaint().size() == 2 && paintedWear > 0.99f &&
              std::abs(restoredTerrain->wearAt(0, 0) - paintedWear) < 1.0e-6f, "terrain wear paint restored");
        const auto *restoredGrove = restoredTerrain && !restoredTerrain->children().empty()
                                        ? dynamic_cast<const ForestInstance *>(restoredTerrain->children()[0])
                                        : nullptr;
        check(restoredGrove && restoredGrove->handPlacedTrees().size() == 1 &&
              restoredGrove->handPlacedTrees()[0].position.x == 3.5f &&
              restoredGrove->handPlacedTrees()[0].scale == 1.5f && restoredGrove->handPlacedTrees()[0].variant == 7U,
              "forest placed trees restored");
        Environment restoredEnvironment{authoredReloaded};
        york::render::SkySettings restoredSky;
        std::vector<york::types::Light> restoredLights;
        york::render::PostProcessSettings restoredPost;
        restoredEnvironment.applyPost(restoredPost);
        check(restoredEnvironment.apply(restoredSky, restoredLights) &&
              std::abs(restoredSky.fogDensity - 0.02f) < 1.0e-6f &&
              std::abs(restoredPost.bloomIntensity - 0.4f) < 1.0e-6f,
              "restored environment reaches frame settings");

        // ---- failure must not touch the World --------------------------------
        const std::string before = scene::serialize(reloaded, reloadedContext, {});
        const std::string broken[] = {
            "{",
            R"({"format": "york.scene", "schemaVersion": 99, "instances": []})",
            R"({"format": "york.scene", "schemaVersion": 1, "instances": [{"class": "Teapot", "id": 1}]})",
            R"({"format": "york.scene", "schemaVersion": 1, "instances": [{"class": "Part", "id": 1, "properties": {"Size": [1, 0, 1]}}]})",
            R"({"format": "york.scene", "schemaVersion": 1, "instances": [{"class": "Terrain", "id": 1, "terrainSculpt": [[99999999, 2]]}]})",
            R"({"format": "york.scene", "schemaVersion": 1, "instances": [{"class": "Terrain", "id": 1, "terrainSculpt": [[1, 2], [1, 3]]}]})",
            R"({"format": "york.scene", "schemaVersion": 1, "instances": [{"class": "Terrain", "id": 1, "terrainWear": [[1, 2]]}]})",
            R"({"format": "york.scene", "schemaVersion": 1, "instances": [{"class": "Part", "id": 1, "forestTrees": [[0, 0, 1, 0, 0]]}]})",
            R"({"format": "york.scene", "schemaVersion": 1, "instances": [{"class": "Part", "id": 1}, {"class": "Part", "id": 1}]})",
        };
        for (const std::string &text : broken) {
            bool rejected = false;
            try {
                auto bad = scene::parse(text, reloadedContext);
                scene::replaceWorldContent(reloaded, std::move(bad), reloadedContext, {});
            } catch (const std::runtime_error &) {
                rejected = true;
            }
            check(rejected, "malformed scene accepted: " + text);
        }
        check(scene::serialize(reloaded, reloadedContext, {}) == before, "a failed load changed the World");

        // Unknown properties are reported, not fatal.
        auto lenient = scene::parse(
            R"({"format": "york.scene", "schemaVersion": 1, "instances": [{"class": "Part", "id": 7, "properties": {"Sparkle": 3}}]})",
            reloadedContext);
        check(lenient.roots.size() == 1 && lenient.warnings.size() == 1, "unknown property should warn");

        // Engine-owned children survive a Replace and are never saved.
        World hosted;
        auto &camera = hosted.addChild(std::make_unique<CameraInstance>("EngineCamera"));
        hosted.addChild(Registry::instance().create("Part"));
        const scene::KeepPredicate engineOwned = [&](const Instance &i) { return &i == &camera; };
        const std::string hostedSave = scene::serialize(hosted, {}, engineOwned);
        check(hostedSave.find("EngineCamera") == std::string::npos, "engine camera must not be saved");
        scene::replaceWorldContent(hosted, scene::parse(saved, {}), {}, engineOwned);
        check(!camera.isDestroyed() && hosted.children().front() == &camera, "engine camera kept on Replace");
        check(hosted.children().size() == 6, "scene content attached beside the engine camera");

        // Atomic file save.
        const fs::path file = fs::temp_directory_path() / "york-scene-test" / "scenes" / "test.yorkscene";
        scene::writeFileAtomically(file, saved);
        check(scene::readFile(file) == saved, "file round trip");
        fs::remove_all(file.parent_path().parent_path());
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cout << "scene document ok\n";
    return 0;
}
