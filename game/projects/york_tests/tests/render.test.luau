-- Rendering from any camera into an image, in a real game world.
local T = require("york/test")

local function cameraAt(position: vector, target: vector)
	local camera = Instance.new("Camera")
	local forward = vector.normalize(target - position)
	camera.PFrame = PFrame.new(position, Quaternion.lookAt(forward, Vector3.new(0, 1, 0)))
	return camera
end

local function block(name: string, color: Color3, x: number)
	local part = Instance.new("Part")
	part.Name = name
	part.Size = Vector3.new(4, 4, 4)
	part.BodyMode = "Static"
	part.Color = color
	part.Position = Vector3.new(x, 2.5, 0)
	part.Parent = game.World
end

T.describe("render", function()
	T.test("each camera sees its own side of the world", function(t)
		block("Red", Color3.new(1, 0, 0), -15)
		block("Blue", Color3.new(0, 0.2, 1), 15)
		t:waitFrames(2)
		local left = game.Graphics:Capture(cameraAt(Vector3.new(-15, 3, 9), Vector3.new(-15, 2.5, 0)), 320, 180)
		local right = game.Graphics:Capture(cameraAt(Vector3.new(15, 3, 9), Vector3.new(15, 2.5, 0)), 320, 180)
		local a, b = left:Average(), right:Average()
		t:expect(a.R):toBeGreaterThan(a.B)
		t:expect(b.B):toBeGreaterThan(b.R)
		t:expect(left:Difference(right)):toBeGreaterThan(0.02)
		t:expect(t:screenshot("left", cameraAt(Vector3.new(-15, 3, 9), Vector3.new(-15, 2.5, 0)), 640, 360)):toMatch("left%.png$")
		t:expect(right:Save("right")):toMatch("right%.png$")
	end)

	T.test("a dedicated server cannot capture", { scenario = "server" }, function(t)
		t:expect(function()
			game.Graphics:Capture()
		end):toThrow("headless")
	end)

	T.test("network clients render their replicated world", { scenario = "network", clients = 2 }, {
		server = function(t)
			block("Marker", Color3.new(0, 1, 0), 0)
			t:barrier("built")
		end,
		client = function(t, index)
			t:barrier("built")
			t:waitUntil(function()
				return game.World:FindFirstChild("Marker")
			end, 5)
			local image = game.Graphics:Capture(cameraAt(Vector3.new(0, 3, 8), Vector3.new(0, 2.5, 0)), 160, 90)
			local average = image:Average()
			t:expect(average.G):toBeGreaterThan(average.R)
			image:Save(`client{index}`)
		end,
	})
end)
