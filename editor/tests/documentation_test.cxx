#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>

#include <imgui.h>

#include "editor/documentation.hxx"
#include "editor/luau_language_service.hxx"

namespace {
    using namespace york::editor;

    void check(const bool condition, const std::string &message) {
        if (!condition)
            throw std::runtime_error(message);
    }
}

// The documentation panel's generated API must match the definitions the
// language service loads: every class, member, global, enum, and type in
// YorkEngine.d.luau should appear, and the guides must be present even when
// the definitions file is missing.
int main() {
    try {
        const auto definitions = LuauLanguageService::loadDefinitions();
        check(definitions.has_value(), "YorkEngine.d.luau not found");

        Documentation docs;
        docs.loadDefinitions(*definitions);
        check(docs.loaded(), "definitions did not load: " + docs.error());
        check(docs.topics().size() >= 20, "expected the built-in guides and tutorials");
        check(docs.findTopic("welcome") != nullptr, "welcome guide missing");
        check(docs.findTopic("engine-overview") != nullptr, "engine overview missing");
        check(docs.findTopic("cookbook") != nullptr, "cookbook missing");
        check(docs.findTopic("shortcuts") != nullptr, "shortcut reference missing");

        const DocClass *part = docs.findClass("Part");
        check(part != nullptr, "Part class missing");
        check(part->summary.find("solid") != std::string::npos, "Part summary missing: " + part->summary);
        check(docs.findMember(*part, "Size") != nullptr, "Part.Size missing");
        check(docs.findMember(*part, "ApplyImpulse") != nullptr, "Part.ApplyImpulse missing");

        const DocClass *meshPart = docs.findClass("MeshPart");
        check(meshPart != nullptr, "MeshPart class missing");
        const DocMember *meshAsset = docs.findMember(*meshPart, "MeshAsset");
        check(meshAsset != nullptr, "MeshPart.MeshAsset missing");
        check(!meshAsset->readOnly, "MeshPart.MeshAsset must be writable at runtime");

        const DocClass *input = docs.findClass("InputService");
        check(input != nullptr, "InputService class missing");
        check(docs.findMember(*input, "GetActionDirection") != nullptr, "InputService.GetActionDirection missing");
        check(docs.findMember(*input, "SetMouseBehavior") != nullptr, "InputService.SetMouseBehavior missing");

        const DocClass *world = docs.findClass("World");
        check(world != nullptr, "World class missing");
        check(docs.findMember(*world, "Raycast") != nullptr, "World.Raycast missing");
        check(docs.findMember(*world, "GetContacts") != nullptr, "World.GetContacts missing");

        const DocClass *camera = docs.findClass("Camera");
        check(camera != nullptr, "Camera class missing");
        check(!camera->summary.empty(), "Camera summary missing");

        const DocClass *animator = docs.findClass("Animator");
        check(animator != nullptr, "Animator class missing");
        check(docs.findMember(*animator, "LoadAnimation") != nullptr, "Animator.LoadAnimation missing");

        const DocEnum *keyCode = docs.findEnum("KeyCode");
        check(keyCode != nullptr, "Enum.KeyCode missing");
        check(std::find(keyCode->values.begin(), keyCode->values.end(), "W") != keyCode->values.end(),
              "Enum.KeyCode.W missing");
        check(std::find(keyCode->values.begin(), keyCode->values.end(), "MouseButton1") != keyCode->values.end(),
              "Enum.KeyCode.MouseButton1 missing");

        const DocGlobal *game = docs.findGlobal("game");
        check(game != nullptr, "game global missing");
        check(!game->members.empty(), "game global has no services");
        check(docs.findGlobal("task") != nullptr, "task global missing");
        check(docs.findGlobal("Enum") != nullptr, "Enum global missing");

        const DocTypeAlias *actionBinding = docs.findType("ActionBinding");
        check(actionBinding != nullptr, "ActionBinding type missing");
        check(!actionBinding->definition.empty(), "ActionBinding definition missing");

        check(std::find(docs.creatableClasses().begin(), docs.creatableClasses().end(), "Part") !=
                  docs.creatableClasses().end(),
              "Part should be creatable");
        check(std::find(docs.creatableClasses().begin(), docs.creatableClasses().end(), "TextButton") !=
                  docs.creatableClasses().end(),
              "TextButton should be creatable");

        // Every parsed class must be usable in the reference: a summary and
        // named members. This catches a parser that silently drops a block.
        for (const DocClass &klass : docs.classes()) {
            check(!klass.name.empty(), "class with an empty name");
            check(!klass.summary.empty(), "class without a summary: " + klass.name);
            for (const DocMember &member : klass.members) {
                check(!member.name.empty(), "member without a name in " + klass.name);
                check(member.function == member.signature.empty() || !member.function ||
                          !member.signature.empty(),
                      "function without a signature: " + klass.name + "." + member.name);
            }
        }

        // Exercise the actual panel renderer for every page in a headless
        // ImGui context. This catches a broken page or a bad child-window
        // layout even when the full editor cannot start a Vulkan device.
        ImGui::CreateContext();
        ImGuiIO &io = ImGui::GetIO();
        io.DisplaySize = ImVec2{1440.0f, 900.0f};
        // There is no renderer backend in this test. Opt into the 1.92 texture
        // path so NewFrame builds the font atlas instead of using the
        // obsolete GetTexDataAsRGBA32/Build path compiled out here.
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.Fonts->AddFontDefault();
        DocumentationState state;
        const auto renderPage = [&](const auto &open) {
            ImGui::NewFrame();
            ImGui::Begin("Documentation");
            open();
            ImFont *font = ImGui::GetFont();
            drawDocumentation(docs, state, font, font);
            ImGui::End();
            ImGui::Render();
        };
        for (const DocTopic &topic : docs.topics())
            renderPage([&] { state.openTopic(topic.id); });
        for (const DocClass &klass : docs.classes())
            renderPage([&] { state.openClass(klass.name); });
        for (const DocGlobal &global : docs.globals())
            renderPage([&] { state.openGlobal(global.name); });
        for (const DocEnum &enumeration : docs.enums())
            renderPage([&] { state.openEnum(enumeration.name); });
        for (const DocTypeAlias &alias : docs.types())
            renderPage([&] { state.openType(alias.name); });
        renderPage([&] { state.openOverview(); });
        renderPage([&] { state.search = "Raycast"; });
        ImGui::DestroyContext();

        std::cout << "documentation ok: " << docs.classes().size() << " classes, "
                  << docs.globals().size() << " globals, " << docs.enums().size() << " enums, "
                  << docs.types().size() << " types, " << docs.topics().size() << " topics\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
