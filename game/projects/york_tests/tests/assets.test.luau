-- Assets load on other threads and report to scripts without blocking them.
local T = require("york/test")

local SKIN = "7196ead0-57f7-420c-bcff-1d2563343f5c" -- tests/assets/source/simple_skin.gltf

T.describe("assets", function()
	T.test("a load reports progress and completes", function(t)
		local handle = game.Assets:Load(SKIN)
		t:expect(handle:GetTotal()):toBe(1)
		local result: boolean? = nil
		handle.Completed:Connect(function(success) result = success end)
		t:waitUntil(function() return result ~= nil end, 10, "the load never completed")
		t:expect(result):toBe(true)
		t:expect(handle:IsDone()):toBe(true)
		t:expect(handle:GetProgress()):toBe(1)
		t:expect(game.Assets:GetStatus(SKIN)):toBe("Ready")
		t:expect(game.Assets:IsLoaded(SKIN)):toBe(true)
	end)

	T.test("a loaded asset reports its memory", function(t)
		game.Assets:Load(SKIN):Wait()
		local info = game.Assets:GetMemory(SKIN)
		t:expect(info ~= nil):toBe(true)
		t:expect(info.Status):toBe("Ready")
		t:expect(info.Kind):toBe("Model")
		t:expect(info.GpuBytes):toBeGreaterThan(0)
		local totals = game.Assets:GetMemory()
		t:expect(totals.Loaded):toBeGreaterThan(0)
		t:expect(totals.GpuBytes >= info.GpuBytes):toBe(true)
		t:expect(totals.ProcessBytes):toBeGreaterThan(0)
	end)

	T.test("an unknown asset fails instead of hanging", function(t)
		local handle = game.Assets:Load("00000000-0000-0000-0000-000000000000")
		t:expect(handle:IsDone()):toBe(true)
		t:expect(handle:GetFailed()):toBe(1)
		t:expect(handle:Wait()):toBe(false)
	end)

	T.test("groups load together", function(t)
		game.Assets:CreateGroup("level", { SKIN })
		t:expect(#game.Assets:GetGroups()):toBeGreaterThan(0)
		t:expect(game.Assets:LoadGroup("level"):Wait()):toBe(true)
	end)

	T.test("Wait yields the task and resumes when the load is done", function(t)
		game.Assets:Unload(SKIN)
		local resumed = false
		task.spawn(function()
			game.Assets:Load(SKIN):Wait()
			resumed = true
		end)
		t:waitUntil(function() return resumed end, 10, "Wait never resumed")
	end)

	T.test("an unloaded asset is freed, and a MeshPart using it blocks that", function(t)
		game.Assets:Load(SKIN):Wait()
		local part = Instance.new("MeshPart")
		part.MeshAsset = SKIN
		part.Parent = game.World
		t:expect(game.Assets:Unload(SKIN)):toBe(false)
		part:Destroy()
		t:expect(game.Assets:Unload(SKIN)):toBe(true)
		t:expect(game.Assets:GetStatus(SKIN)):toBe("Unloaded")
	end)
end)
