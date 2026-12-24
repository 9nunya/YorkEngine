-- The engine's loading state, as a script sees it.
local T = require("york/test")

T.describe("loading", function()
	T.test("a script runs only once the engine has reached the project phase", function(t)
		local phase = game.Loading:GetPhase()
		t:expect(phase == "Project" or phase == "Ready"):toBe(true)
	end)

	T.test("progress and stage are readable", function(t)
		local progress = game.Loading:GetProgress()
		t:expect(progress):toBeGreaterThan(0.5)
		t:expect(#game.Loading:GetStage()):toBeGreaterThan(0)
		t:expect(game.Loading:GetElapsed()):toBeGreaterThan(0)
	end)

	T.test("the timeline names the engine's stages in order", function(t)
		local timeline = game.Loading:GetTimeline()
		t:expect(#timeline):toBeGreaterThan(3)
		local previous = -1
		for _, mark in timeline do
			t:expect(mark.Time >= previous):toBe(true)
			previous = mark.Time
		end
	end)

	T.test("Ready is announced on the script thread, and the service is reachable by name", function(t)
		t:waitFrames(2)
		t:expect(game.Loading:IsReady()):toBe(true)
		t:expect(game:GetService("LoadingService") == game.Loading):toBe(true)
	end)
	T.test("a ScreenGui with ResetOnLoad off survives a scene change", function(t)
		local keeper = Instance.new("ScreenGui")
		keeper.Name = "KeepMe"
		keeper.ResetOnLoad = false
		keeper.Parent = game.World
		local doomed = Instance.new("ScreenGui")
		doomed.Name = "DropMe"
		doomed.Parent = game.World
		game.SceneService:LoadScene("empty")
		t:waitFrames(3)
		t:expect(game.World:FindFirstChild("KeepMe") ~= nil):toBe(true)
		t:expect(game.World:FindFirstChild("DropMe") == nil):toBe(true)
		keeper:Destroy()
	end)
	T.test("a scene change announces itself on game.Loading", function(t)
		local loaded
		game.Loading.SceneLoaded:Connect(function(name) loaded = name end)
		game.SceneService:LoadScene("empty")
		t:expect(game.Loading:IsSceneLoading()):toBe(true)
		t:waitFrames(4)
		t:expect(game.Loading:IsSceneLoading()):toBe(false)
		t:expect(loaded):toBe("empty")
		t:expect(game.Loading:GetSceneProgress()):toBe(1)
	end)
end)
