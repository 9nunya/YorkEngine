-- Real physics in each single-process scenario. Waits are simulated seconds.
local T = require("york/test")
local arena = require("arena")

T.describe("physics", function()
	T.test("a dropped ball comes to rest on the floor", function(t)
		local ball = arena.dropBall("Ball", 0, 5)
		t:wait(3)
		t:expect(ball.Position.Y):toBeCloseTo(arena.FLOOR_TOP + 0.5, 0.05)
		t:expect(vector.magnitude(ball.Velocity)):toBeLessThan(0.05)
	end)

	T.test("free fall matches g after one simulated second", { setup = "empty" }, function(t)
		local ball = arena.dropBall("Faller", 0, 100)
		local start = ball.Position.Y
		t:wait(1)
		-- s = g t^2 / 2 = 4.905 m; PBD damping keeps it a little short.
		t:expect(start - ball.Position.Y):toBeCloseTo(4.905, 0.15)
	end)

	T.test("the same drop lands the same way every run", function(t)
		local ball = arena.dropBall("Repeat", 0.37, 4)
		ball.Velocity = Vector3.new(1.5, 0, 0.25)
		t:wait(2)
		local first = ball.Position
		-- One physics worker (the default) is bit-reproducible, whatever the
		-- speed: asap and realtime runs land on exactly the same spot.
		t:set("landing", first)
		-- YorkTestDeterminism compares this line across runs and speeds.
		print(string.format("landing %.9f %.9f %.9f", first.X, first.Y, first.Z))
		t:expect(first.X):toBeGreaterThan(0.37)
	end)
end)

T.describe("server", function()
	T.test("runs physics with no window", { scenario = "server" }, function(t)
		t:expect(game.WindowService):toBeNil()
		local ball = arena.dropBall("ServerBall", 2, 3)
		t:waitUntil(function()
			return ball.Position.Y < arena.FLOOR_TOP + 0.6
		end, 5, "the ball never reached the floor")
	end)

	T.test("can use server modules but not client ones", { scenario = "server" }, function(t)
		local score = require("server/score")
		t:expect(score.award("alice", 3)):toBe(3)
		t:expect(function()
			require("client/hud")
		end):toThrow("client-only")
	end)
end)

T.describe("client", function()
	T.test("can use client modules but not server ones", { scenario = "client" }, function(t)
		local hud = require("client/hud")
		t:expect(hud.label(7)):toBe("Score: 7")
		t:expect(function()
			require("server/score")
		end):toThrow("server-only")
	end)
end)

T.describe("speed", function()
	T.test("realtime runs at the wall clock's pace", { speed = "realtime" }, function(t)
		local before = os.clock()
		t:wait(0.5)
		t:expect(t:time()):toBeCloseTo(0.5, 0.05)
		t:expect(os.clock() - before):toBeGreaterThan(0.35)
	end)

	T.test("asap keeps simulated time while skipping the waiting", { speed = "asap", timeout = 120 }, function(t)
		local before = os.clock()
		t:wait(60)
		t:expect(t:time()):toBeCloseTo(60, 0.05)
		-- A simulated minute takes far less than a real one.
		t:expect(os.clock() - before):toBeLessThan(30)
	end)
end)

T.describe("hooks", function()
	local log = {}
	T.beforeEach(function()
		table.insert(log, "before")
	end)
	T.afterEach(function()
		table.insert(log, "after")
	end)
	T.test("run around each test in its own engine", function(t)
		table.insert(log, "body")
		t:expect(log):toEqual({ "before", "body" })
	end)

	T.skip("a skipped test is listed but never booted", function(t)
		t:fail("this should not run")
	end)
end)
