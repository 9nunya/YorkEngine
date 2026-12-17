#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include "engine/core/engine.hxx"
#include "engine/scripting/luau_runtime.hxx"

// game.Graphics:Capture / Screenshot: a script renders the World from any
// Camera (parented or not) into an offscreen image and reads it back, and a
// headless engine refuses cleanly. Renders behind an invisible window.
namespace {
    namespace fs = std::filesystem;

    void check(const bool value, const std::string &message) {
        if (!value) throw std::runtime_error(message);
    }
}

int main() {
    try {
        using namespace york::engine;
        const fs::path out = fs::temp_directory_path() / "york_camera_capture_test";
        fs::remove_all(out);
        fs::create_directories(out);
        {
            Engine engine{EngineConfig{.windowWidth = 320, .windowHeight = 180, .fileSystemRoot = out,
                                       .windowVisible = false, .offscreen = true}};
            engine.initialize();

            // Two bright parts at opposite sides of the origin, and two
            // cameras: one looks at the red one, one at the green one.
            const std::string error = engine.scripting().execute(R"luau(
                local function part(color, x)
                    local p = Instance.new("Part")
                    p.Size = Vector3.new(6, 6, 6)
                    p.Color = color
                    p.BodyMode = "Static"
                    p.Position = Vector3.new(x, 0, 0)
                    p.Parent = game.World
                end
                part(Color3.new(1, 0, 0), -20)
                part(Color3.new(0, 1, 0), 20)

                local left = Instance.new("Camera")
                left.PFrame = PFrame.new(Vector3.new(-20, 0, 8), Quaternion.lookAt(Vector3.new(0, 0, -1), Vector3.new(0, 1, 0)))
                left.Parent = game.World
                -- Never parented: captures work from a free-standing camera too.
                local right = Instance.new("Camera")
                right.PFrame = PFrame.new(Vector3.new(20, 0, 8), Quaternion.lookAt(Vector3.new(0, 0, -1), Vector3.new(0, 1, 0)))

                local a = game.Graphics:Capture(left, 160, 90)
                local b = game.Graphics:Capture(right, 160, 90)
                assert(a.Width == 160 and a.Height == 90, "size " .. a.Width .. "x" .. a.Height)
                local ca, cb = a:Average(), b:Average()
                print(("left avg %.3f %.3f %.3f  right avg %.3f %.3f %.3f  diff %.3f"):format(
                    ca.R, ca.G, ca.B, cb.R, cb.G, cb.B, a:Difference(b)))
                assert(ca.R > ca.G, "left camera should see the red part")
                assert(cb.G > cb.R, "right camera should see the green part")
                assert(a:Difference(b) > 0.02, "the two cameras rendered the same image")
                local centre = a:GetPixel(80, 45)
                assert(centre.R > 0.2 and centre.R > centre.G, "centre pixel is not red")

                local written = game.Graphics:Screenshot("shots/left", left, 64, 64)
                assert(written:sub(-4) == ".png", written)
                assert(b:Save("shots/right.png"):sub(-9) == "right.png")
                assert(not pcall(function() a:Save("../escape.png") end), "Save escaped the folder")
                assert(not pcall(function() a:GetPixel(160, 0) end), "GetPixel out of range")
                local default = game.Graphics:Capture()   -- current camera, window size
                assert(default.Width > 0 and default.Height > 0)
            )luau", "camera_capture");
            check(error.empty(), "luau: " + error);
            check(fs::file_size(out / "shots" / "left.png") > 64 * 64 * 4, "left.png missing or truncated");
            check(fs::is_regular_file(out / "shots" / "right.png"), "right.png missing");
            check(!fs::exists(out.parent_path() / "escape.png"), "escape.png was written");

            // The window keeps rendering normally afterwards.
            engine.step(1.0f / 60.0f);
            engine.render();

            // Inside run() scripts execute on the simulation worker; a capture
            // there is handed to the main thread and waited for.
            const std::string heartbeat = engine.scripting().execute(R"luau(
                local captured = 0
                local connection
                connection = game:GetService("RunService").Heartbeat:Connect(function()
                    local image = game.Graphics:Capture(nil, 40, 30)
                    assert(image.Width == 40)
                    captured += 1
                    if captured >= 3 then
                        connection:Disconnect()
                        local done = Instance.new("Folder")
                        done.Name = "CapturedInRun"
                        done.Parent = game.World
                    end
                end)
            )luau", "run_capture");
            check(heartbeat.empty(), "luau: " + heartbeat);
            engine.setFrameLimit(12);
            engine.run();
            const std::string counted = engine.scripting().execute(
                "assert(game.World:FindFirstChild('CapturedInRun'), 'no capture completed inside run()')", "run_capture_check");
            check(counted.empty(), "luau: " + counted);

            // C++ API: same capture with the UI flag, from the default camera.
            const CameraCapture direct = engine.captureCamera(nullptr, 48, 32);
            check(direct.width == 48 && direct.height == 32 && direct.rgba.size() == 48 * 32 * 4, "direct capture size");
        }
        {
            Engine server{EngineConfig{.windowVisible = false, .headless = true}};
            server.initialize();
            const std::string error = server.scripting().execute(R"luau(
                local ok, message = pcall(function() return game.Graphics:Capture() end)
                assert(not ok, "headless capture should fail")
                assert(tostring(message):find("headless"), tostring(message))
            )luau", "headless_capture");
            check(error.empty(), "luau: " + error);
        }
        fs::remove_all(out);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cout << "camera capture ok\n";
    return 0;
}
