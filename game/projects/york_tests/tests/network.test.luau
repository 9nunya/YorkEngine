-- One dedicated server and several clients in one process, over localhost.
-- Role-specific code goes in a { server = fn, client = fn } table; modules
-- of one side are required inside that side's body.
local T = require("york/test")

T.describe("network", function()
	T.test("every client joins the server", { scenario = "network", clients = 2 }, {
		server = function(t)
			t:expect(#game.Net.GetPlayers()):toBe(2)
			t:barrier("joined")
		end,
		client = function(t, index)
			t:expect(game.Net.GetRole()):toBe("Client")
			t:expect(index >= 1 and index <= 2):toBe(true)
			t:barrier("joined")
		end,
	})

	T.test("parts the server makes reach every client", { scenario = "network", clients = 4 }, {
		server = function(t)
			local beacon = Instance.new("Part")
			beacon.Name = "Beacon"
			beacon.BodyMode = "Static"
			beacon.Position = Vector3.new(3, 4, 5)
			beacon.Parent = game.World
			t:set("beacon", beacon.Position)
			t:barrier("seen")
			-- Move it: the update must reach the clients too.
			beacon.Position = Vector3.new(-3, 6, 0)
			t:barrier("moved")
		end,
		client = function(t)
			local expected = t:waitFor("beacon")
			local beacon = t:waitUntil(function()
				return game.World:FindFirstChild("Beacon")
			end, 5, "the beacon never replicated")
			t:waitUntil(function()
				return vector.magnitude(beacon.Position - expected) < 1e-3
			end, 5, "the beacon is not where the server put it")
			t:barrier("seen")
			t:waitUntil(function()
				return vector.magnitude(beacon.Position - Vector3.new(-3, 6, 0)) < 1e-3
			end, 5, "the move never replicated")
			t:barrier("moved")
		end,
	})

	T.test("the floor built by the server's entry script replicates", { scenario = "network", clients = 1 }, {
		client = function(t)
			local floor = t:waitUntil(function()
				return game.World:FindFirstChild("Floor")
			end, 5)
			t:expect(floor.Size):toBeCloseTo(Vector3.new(60, 1, 60))
		end,
	})
end)
