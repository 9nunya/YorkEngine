#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>

#include "Luau/BuiltinDefinitions.h"
#include "Luau/ConfigResolver.h"
#include "Luau/FileResolver.h"
#include "Luau/Frontend.h"

namespace {
    struct SourceResolver final : Luau::FileResolver {
        std::string source;
        std::optional<Luau::SourceCode> readSource(const Luau::ModuleName &) override {
            return Luau::SourceCode{source, Luau::SourceCode::Script};
        }
    };

    void report(const std::vector<Luau::TypeError> &errors) {
        for (const auto &error : errors)
            std::cerr << error.location.begin.line + 1 << ':' << error.location.begin.column + 1
                      << ": " << Luau::toString(error) << '\n';
    }
}

int main() {
    try {
        std::ifstream file{YORK_LUAU_DEFINITIONS};
        if (!file) throw std::runtime_error("cannot open YorkEngine.d.luau");
        const std::string definitions{std::istreambuf_iterator<char>{file}, {}};
        SourceResolver resolver;
        Luau::NullConfigResolver config;
        config.defaultConfig.mode = Luau::Mode::Strict;
        Luau::Frontend frontend{Luau::SolverMode::New, &resolver, &config};
        Luau::unfreeze(frontend.globals.globalTypes);
        Luau::registerBuiltinGlobals(frontend, frontend.globals);
        const auto loaded = frontend.loadDefinitionFile(frontend.globals, frontend.globals.globalScope,
                                                        definitions, "@YorkEngine", false);
        Luau::freeze(frontend.globals.globalTypes);
        if (!loaded.success) {
            for (const auto &error : loaded.parseResult.errors) std::cerr << error.what() << '\n';
            if (loaded.module) report(loaded.module->errors);
            throw std::runtime_error("YorkEngine definitions failed to load");
        }

        resolver.source = R"(
            local part = Instance.new("Part")
            part.Position = Vector3.new(1, 2, 3)
            part.BodyMode = "Dynamic"
            part.Parent = game.World
            part:ApplyImpulse(Vector3.new(1, 0, 0))
            part:ApplyForce(Vector3.new(1, 0, 0), Vector3.new(2, 0, 0))
            part:SetMass(2)
            part:SetDamping(0.1, 0.2)
            part:SetContinuousCollision(false)
            local hinge = Instance.new("HingeConstraint")
            local a = Instance.new("Attachment")
            a.Parent = part
            hinge.AttachmentA = a
            hinge:SetLimits(true, -1, 1)
            hinge:SetMotor(true, 2, 20)
            hinge.Broken:Connect(function() hinge.Enabled = false end)
            local motor = Instance.new("MotorConstraint")
            motor:SetTarget(PFrame.new(Vector3.new(1, 0, 0), Quaternion.new(1, 0, 0, 0)))
            game:GetService("RunService").Heartbeat:Connect(function(dt: number) part.Name = tostring(dt) end)
            game.SceneService:LoadScene("Main")

            game.World.Gravity = Vector3.new(0, -9.81, 0)
            assert(Enum.KeyCode.Space.Name == "Space")
            assert(Enum.InputActionState.Pressed.Name == "Pressed")

            local input = game.InputService
            if input then
                input:RegisterAction("Jump", Enum.KeyCode.Space)
                input:RegisterAction("Fire", Enum.KeyCode.MouseButton1)
                input:RegisterAction("Aim", { Keys = { Enum.KeyCode.MouseButton2, Enum.KeyCode.ButtonL2 } })
                local firing: boolean = input:IsKeyDown(Enum.KeyCode.MouseButton1)
                assert(Enum.KeyCode.MouseButton3.Name == "MouseButton3" and not firing)
                input:SetMouseBehavior(Enum.MouseBehavior.LockCurrentPosition)
                local behavior: EnumItem = input:GetMouseBehavior()
                input:SetMouseBehavior(Enum.MouseBehavior.LockCenter)
                input:SetMouseBehavior(Enum.MouseBehavior.Default)
                assert(behavior.Value >= 0)
                input:RegisterAction("Move", {
                    Direction = {
                        Up = Enum.KeyCode.W,
                        Down = Enum.KeyCode.S,
                        Left = Enum.KeyCode.A,
                        Right = Enum.KeyCode.D,
                    },
                })
                input.ActionChanged:Connect(function(action, state, direction)
                    part.Name = action .. state.Name .. tostring(direction.x)
                end)
                input:OnActionPress("Jump"):Connect(function(action, state)
                    part.Name = action .. state.Name
                end)
                input:OnKeyPress(Enum.KeyCode.Space):Connect(function(name)
                    part.Name = name
                end)
                local direction = input:GetActionDirection("Move")
                part.Position = direction * 0.5
            end

            if game.WindowService then
                game.WindowService:SetFullscreen(false)
                game.WindowService:SetBorderless(true)
            end
            if game.FileSystem then
                game.FileSystem:WriteFile("save.txt", "data")
            end

            task.spawn(function()
                local elapsed = task.wait(0.1)
                part.Name = tostring(elapsed)
            end)
            task.defer(function() part.Name = "deferred" end)

            local gui = Instance.new("ScreenGui")
            gui.DisplayOrder = 1
            local panel = Instance.new("Frame")
            panel.AnchorPoint = Vector2.new(0.5, 0.5)
            panel.Position = UDim2.fromScale(0.5, 0.5)
            panel.Size = UDim2.new(0.4, 0, 0, 120)
            panel.BackgroundColor3 = Color3.new(0.1, 0.1, 0.1)
            panel.AutomaticSize = "Y"
            panel.Parent = gui
            local corner = Instance.new("UICorner")
            corner.CornerRadius = UDim.new(0, 8)
            corner.Parent = panel
            local list = Instance.new("UIListLayout")
            list.FillDirection = "Vertical"
            list.Padding = UDim.new(0, 4)
            list.Parent = panel
            local play = Instance.new("TextButton")
            play.Text = "Play"
            play.TextXAlignment = "Center"
            play.Size = UDim2.new(1, 0, 0, 32)
            play.Parent = panel
            play.Activated:Connect(function() gui.Enabled = false end)
            play.MouseEnter:Connect(function(x: number, y: number) play.Text = tostring(x + y) end)
            local name = Instance.new("TextBox")
            name.PlaceholderText = "Name"
            name.FocusLost:Connect(function(submitted: boolean) if submitted then part.Name = name.Text end end)
            local width: number = panel.AbsoluteSize.x + play.TextBounds.y + panel.Size.X.Offset
            assert(width >= 0)
            local ui = game.UiService
            if ui and ui:IsPointerOverUi() then
                local surface = ui:GetSurfaceSize()
                assert(surface.x > 0)
            end
            gui.Parent = game.World
        )";
        const auto valid = frontend.check("valid.luau");
        if (!valid.errors.empty()) {
            report(valid.errors);
            throw std::runtime_error("valid YorkEngine script did not typecheck");
        }
        resolver.source = R"(
            local hinge = Instance.new("HingeConstraint")
            hinge:SetMotor(true, "fast", 2)
        )";
        const auto invalid = frontend.check("invalid.luau");
        if (invalid.errors.empty()) throw std::runtime_error("invalid motor speed was accepted by the type checker");
        resolver.source = R"(
            local label = Instance.new("TextLabel")
            label.TextXAlignment = "Middle"
        )";
        const auto invalidUi = frontend.check("invalid_ui.luau");
        if (invalidUi.errors.empty()) throw std::runtime_error("an unknown TextXAlignment was accepted by the type checker");
    } catch (const std::exception &error) {
        std::cerr << "LuauDefinitionsTest: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
