#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "engine/core/world/world.hxx"
#include "engine/scripting/luau_runtime.hxx"
#include "engine/ui/gui_object.hxx"
#include "engine/ui/ui_service.hxx"

// Luau builds a ScreenGui -> Frame -> TextButton tree, the UiService lays it
// out at a known surface size, and simulated pointer frames click it: the
// layout results, the event signals and destroying a button from inside its
// own callback are all checked from both sides.
namespace {
    void check(const bool value, const std::string &message) {
        if (!value) throw std::runtime_error(message);
    }

    void run(york::engine::LuauRuntime &runtime, const std::string &source, const char *name) {
        const std::string error = runtime.execute(source, name);
        check(error.empty(), std::string{name} + ": " + error);
    }

    void requireNoDiagnostics(york::engine::LuauRuntime &runtime) {
        const auto diagnostics = runtime.takeDiagnostics();
        for (const auto &diagnostic : diagnostics) std::cerr << diagnostic << '\n';
        check(diagnostics.empty(), "a UI callback raised an error");
    }

    york::engine::Instance *find(york::engine::Instance &root, const std::string &name) {
        for (york::engine::Instance *instance : root.descendants())
            if (instance->name() == name) return instance;
        return nullptr;
    }

    // One pointer frame at `point` with the left button held or not.
    york::engine::UiInputFrame pointerAt(const glm::vec2 point, const bool leftDown) {
        york::engine::UiInputFrame frame;
        frame.pointerPresent = true;
        frame.pointer = point;
        frame.buttons[0] = leftDown;
        return frame;
    }

    void click(york::engine::UiService &ui, const glm::vec2 point) {
        ui.update(1.0f / 60.0f, pointerAt(point, false));
        ui.update(1.0f / 60.0f, pointerAt(point, true));
        ui.update(1.0f / 60.0f, pointerAt(point, false));
    }
}

int main() {
    try {
        york::engine::World world;
        york::engine::UiService ui{world};
        york::engine::LuauRuntime runtime{world};
        runtime.setUi(ui);

        run(runtime, R"(
            local gui = Instance.new("ScreenGui")
            gui.Name = "Hud"
            gui.DisplayOrder = 2
            assert(gui.Enabled == true and gui.DisplayOrder == 2)

            local frame = Instance.new("Frame")
            frame.Name = "Panel"
            frame.AnchorPoint = Vector2.new(0.5, 0.5)
            frame.Position = UDim2.fromScale(0.5, 0.5)
            frame.Size = UDim2.new(0.5, 0, 0.5, 0)
            frame.BackgroundColor3 = Color3.new(0.1, 0.2, 0.3)
            frame.BackgroundTransparency = 0.25
            frame.Parent = gui

            local button = Instance.new("TextButton")
            button.Name = "Play"
            button.Position = UDim2.new(0, 10, 0, 20)
            button.Size = UDim2.fromOffset(100, 40)
            button.Text = "Play"
            button.TextSize = 18
            button.TextXAlignment = "Left"
            button.TextColor3 = Color3.new(1, 1, 1)
            button.Parent = frame

            local corner = Instance.new("UICorner")
            corner.CornerRadius = UDim.new(0, 6)
            corner.Parent = button
            local stroke = Instance.new("UIStroke")
            stroke.Thickness = 2
            stroke.Color = Color3.new(1, 0, 0)
            stroke.Parent = button

            -- Values read back as they were set.
            assert(button.Position.X.Offset == 10 and button.Position.Y.Offset == 20)
            assert(button.Size == UDim2.fromOffset(100, 40))
            assert(frame.Size.X.Scale == 0.5 and frame.Size.Y.Scale == 0.5)
            assert(frame.AnchorPoint == vector.create(0.5, 0.5, 0))
            assert(math.abs(frame.BackgroundTransparency - 0.25) < 1e-6)
            assert(math.abs(frame.BackgroundColor3.G - 0.2) < 1e-6)
            assert(button.Text == "Play" and button.TextSize == 18 and button.TextXAlignment == "Left")
            assert(corner.CornerRadius == UDim.new(0, 6) and corner.CornerRadius.Offset == 6)
            assert(stroke.Thickness == 2 and stroke.Color.R == 1 and stroke.Enabled)
            assert(not pcall(function() button.TextXAlignment = "Middle" end))
            assert(not pcall(function() frame.Text = "frames have no text" end))
            assert(not pcall(function() return UDim2.new(0, math.huge, 0, 0) end))
            assert(tostring(UDim.new(0.5, 3)) == "0.5, 3")

            -- Layouts and modifiers exist and take their properties.
            local list = Instance.new("UIListLayout")
            list.FillDirection = "Horizontal"
            list.Padding = UDim.new(0, 4)
            list.SortOrder = "Name"
            assert(list.FillDirection == "Horizontal" and list.Padding.Offset == 4 and list.SortOrder == "Name")
            list:Destroy()
            local padding = Instance.new("UIPadding")
            padding.PaddingLeft = UDim.new(0, 3)
            assert(padding.PaddingLeft.Offset == 3)
            padding:Destroy()
            local limits = Instance.new("UISizeConstraint")
            limits.MaxSize = Vector2.new(300, 200)
            assert(limits.MaxSize.X == 300)
            limits:Destroy()
            local grid = Instance.new("UIGridLayout")
            grid.CellSize = UDim2.fromOffset(32, 32)
            assert(grid.CellSize.X.Offset == 32)
            grid:Destroy()
            Instance.new("UIAspectRatioConstraint"):Destroy()
            Instance.new("ImageLabel"):Destroy()
            Instance.new("ScrollingFrame"):Destroy()
            Instance.new("TextLabel"):Destroy()

            local clicks = 0
            button.Activated:Connect(function()
                clicks += 1
                button.Name = "Clicked" .. clicks
            end)
            local entered = button.MouseEnter:Connect(function(x: number, y: number)
                frame.Name = string.format("Entered %d %d", x, y)
            end)
            assert(entered.Connected)

            -- Destroyed from inside its own callback.
            local doomed = Instance.new("TextButton")
            doomed.Name = "Doomed"
            doomed.Position = UDim2.fromOffset(10, 200)
            doomed.Size = UDim2.fromOffset(80, 30)
            doomed.Parent = gui
            doomed.MouseButton1Click:Connect(function() doomed:Destroy() end)
            doomed.Activated:Connect(function() error("Activated must not reach a destroyed button") end)

            local box = Instance.new("TextBox")
            box.Name = "Entry"
            box.Position = UDim2.fromOffset(10, 300)
            box.Size = UDim2.fromOffset(200, 30)
            box.PlaceholderText = "name"
            box.Parent = gui
            box.FocusLost:Connect(function(submitted: boolean)
                box.Name = (submitted and "Submitted " or "Cancelled ") .. box.Text
            end)

            gui.Parent = game.World
        )", "ui_build.luau");

        ui.setSurface({800.0f, 600.0f}, 2.0f);
        ui.layout();

        // Scripts see the layout.
        run(runtime, R"(
            local gui = game.World:FindFirstChild("Hud")
            local frame = gui:FindFirstChild("Panel")
            local button = frame:FindFirstChild("Play")
            assert(frame.AbsoluteSize == vector.create(400, 300, 0), tostring(frame.AbsoluteSize))
            assert(frame.AbsolutePosition == vector.create(200, 150, 0), tostring(frame.AbsolutePosition))
            assert(button.AbsolutePosition == vector.create(210, 170, 0), tostring(button.AbsolutePosition))
            assert(button.AbsoluteSize == vector.create(100, 40, 0), tostring(button.AbsoluteSize))
            assert(button.TextBounds.X > 0 and button.TextBounds.Y > 0)
            assert(game.UiService:GetSurfaceSize() == vector.create(800, 600, 0))
            assert(game:GetService("UiService"):IsPointerOverUi() == false)
        )", "ui_layout.luau");

        auto *button = dynamic_cast<york::engine::GuiObject *>(find(world, "Play"));
        check(button != nullptr, "the TextButton is not under the World");
        check(button->absolutePosition() == glm::vec2{210.0f, 170.0f}, "native AbsolutePosition is wrong");
        check(button->corner() != nullptr && button->stroke() != nullptr, "UICorner/UIStroke did not attach");

        // Draw data: rounded fill, stroke and the label's glyphs, with the
        // glyph page uploaded once.
        const york::types::UiDrawData &draw = ui.buildDrawData();
        check(!draw.empty() && !draw.vertices.empty(), "the UI built no quads");
        check(draw.scale == 2.0f && draw.surfaceSize == glm::vec2{800.0f, 600.0f}, "draw data lost the surface");
        bool glyphs = false;
        bool rounded = false;
        bool stroked = false;
        for (const auto &vertex : draw.vertices) {
            glyphs = glyphs || vertex.params.z == york::types::UiMode::Glyph;
            rounded = rounded || (vertex.params.z == york::types::UiMode::Fill && vertex.params.x == 6.0f);
            stroked = stroked || vertex.params.z == york::types::UiMode::Stroke;
        }
        check(glyphs && rounded && stroked, "missing glyph, rounded fill or stroke quads");
        check(!draw.uploads.empty(), "the glyph atlas was not uploaded");
        ui.frameSubmitted();
        check(ui.buildDrawData().uploads.empty(), "an uploaded atlas page was sent again");
        ui.frameSubmitted();

        // Hover, then click: MouseEnter(x, y) and Activated reach Luau.
        const glm::vec2 onButton{250.0f, 190.0f};
        ui.update(1.0f / 60.0f, pointerAt(onButton, false));
        check(ui.sinksPointer() && ui.pointerOverUi(), "the pointer over a button is not sunk");
        check(find(world, "Entered 250 190") != nullptr, "MouseEnter did not reach Luau with the pointer");
        click(ui, onButton);
        requireNoDiagnostics(runtime);
        check(find(world, "Clicked1") != nullptr, "Activated did not reach Luau");
        click(ui, onButton);
        check(find(world, "Clicked2") != nullptr, "the second click did not fire Activated");

        // Off the UI the game keeps the pointer.
        ui.update(1.0f / 60.0f, pointerAt({700.0f, 20.0f}, false));
        check(!ui.sinksPointer(), "the pointer over nothing is sunk");
        // A press that starts on the game stays the game's over the UI.
        ui.update(1.0f / 60.0f, pointerAt({700.0f, 20.0f}, true));
        ui.update(1.0f / 60.0f, pointerAt(onButton, true));
        check(!ui.sinksPointer(), "a game-owned drag was sunk by the UI");
        ui.update(1.0f / 60.0f, pointerAt(onButton, false));
        check(find(world, "Clicked2") != nullptr, "a drag released over the button activated it");

        // Destroying a button inside its own MouseButton1Click is safe and
        // stops the rest of its events.
        click(ui, {50.0f, 215.0f});
        requireNoDiagnostics(runtime);
        check(find(world, "Doomed") == nullptr, "the self-destroying button is still there");
        for (int i = 0; i < 3; ++i)
            ui.update(1.0f / 60.0f, pointerAt({50.0f, 215.0f}, false));
        (void) ui.buildDrawData();
        ui.frameSubmitted();

        // TextBox: click to focus, type, Enter submits.
        click(ui, {60.0f, 315.0f});
        check(ui.capturesKeyboard(), "clicking a TextBox did not focus it");
        york::engine::UiInputFrame typing = pointerAt({60.0f, 315.0f}, false);
        typing.text = U"hi";
        ui.update(1.0f / 60.0f, typing);
        typing.text.clear();
        typing.editKeys = {york::input::KeyCode::Return};
        ui.update(1.0f / 60.0f, typing);
        requireNoDiagnostics(runtime);
        check(!ui.capturesKeyboard(), "Enter did not release the TextBox");
        check(find(world, "Submitted hi") != nullptr, "FocusLost(true) did not reach Luau with the text");

        // A locked cursor (pointer absent) releases hover.
        york::engine::UiInputFrame locked;
        ui.update(1.0f / 60.0f, locked);
        check(!ui.sinksPointer(), "an absent pointer is still sunk");

        // Destroying the whole tree from Luau leaves nothing dangling.
        run(runtime, R"(
            game.World:FindFirstChild("Hud"):Destroy()
        )", "ui_teardown.luau");
        ui.update(1.0f / 60.0f, pointerAt(onButton, true));
        ui.update(1.0f / 60.0f, pointerAt(onButton, false));
        check(ui.buildDrawData().empty(), "a destroyed ScreenGui still draws");
        requireNoDiagnostics(runtime);
        std::cout << "UI Luau test passed\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
