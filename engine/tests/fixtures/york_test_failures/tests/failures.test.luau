-- Every test here must FAIL, each in a different way: the runner's own
-- regression test (YorkTestRunnerFailures) checks that each one is reported.
local T = require("york/test")

T.test("expectation fails", function(t)
	print("about to compare")
	t:expect(1 + 1):toBe(3)
end)

T.test("script error in a Heartbeat callback", function(t)
	game:GetService("RunService").Heartbeat:Connect(function()
		local missing = nil
		local _ = missing.Field
	end)
	t:wait(1)
end)

T.test("runs past its timeout", { timeout = 0.5 }, function(t)
	t:wait(5)
end)

T.test("barrier nobody else reaches", { scenario = "network", clients = 1 }, {
	server = function(t)
		t:barrier("never", 0.5)
	end,
	client = function(t)
		t:wait(2)
	end,
})

T.test("waitUntil gives up", function(t)
	t:waitUntil(function()
		return false
	end, 0.25, "the condition never held")
end)

T.test("no body for this scenario", { scenario = "server" }, {
	client = function(t) end,
})

T.test("explicit failure", function(t)
	t:fail("told to fail")
end)

T.test("a warning alone does not fail, but this error does", function(t)
	warn("just a warning")
	error("a plain error")
end)
