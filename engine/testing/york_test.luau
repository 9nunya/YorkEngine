--!nonstrict
-- york/test: the YorkEngine test framework (require("york/test")).
--
-- Test files live in <project>/tests/ and end in .test.luau; `york test`
-- finds them, boots a real engine (real World, real physics, the project's
-- own scripts) for every test, and runs it. A test names the scenario it
-- runs in:
--
--   "standalone"  one local game: server and client halves in one VM (default)
--   "server"      a dedicated server alone: only shared + server scripts load
--   "client"      a client's half alone, no server: only shared + client scripts load
--   "network"     one dedicated server plus `clients` clients over localhost
--
-- In "network" the test file runs in every process; give a table of bodies
-- ({ server = fn, client = fn }) to run different code on each side, or one
-- function to run the same code everywhere (t.role tells them apart).
-- Waits are in simulated seconds, so a test means the same thing whether it
-- runs as fast as possible ("asap", the default) or in real time.
--
--   local T = require("york/test")
--   T.describe("physics", function()
--       T.test("a dropped ball lands", { scenario = "server" }, function(t)
--           local ball = Instance.new("Part")
--           ball.Position = Vector3.new(0, 10, 0)
--           ball.Parent = game.World
--           t:wait(2)
--           t:expect(ball.Position.Y):toBeLessThan(10)
--       end)
--   end)

local host = require("york/testhost")

export type Options = {
	scenario: string?,
	clients: number?,
	speed: string?,
	timeout: number?,
	setup: string?,
	workers: number?,
}

local T = {}

-- ---------------------------------------------------------------------------
-- Value formatting and comparison

local function describeValue(value: any, depth: number?): string
	local kind = typeof(value)
	if kind == "string" then
		return string.format("%q", value)
	elseif kind == "vector" then
		return string.format("Vector3(%g, %g, %g)", value.X, value.Y, value.Z)
	elseif kind == "table" then
		if (depth or 0) >= 2 then
			return "{...}"
		end
		local parts = {}
		local count = 0
		for key, item in value do
			count += 1
			if count > 8 then
				table.insert(parts, "...")
				break
			end
			table.insert(parts, `[{describeValue(key, 2)}] = {describeValue(item, (depth or 0) + 1)}`)
		end
		return "{" .. table.concat(parts, ", ") .. "}"
	end
	return tostring(value)
end

local function deepEqual(a: any, b: any, seen: { [any]: any }?): boolean
	if a == b then
		return true
	end
	if typeof(a) ~= "table" or typeof(b) ~= "table" then
		return false
	end
	local visited = seen or {}
	if visited[a] == b then
		return true
	end
	visited[a] = b
	for key, value in a do
		if not deepEqual(value, b[key], visited) then
			return false
		end
	end
	for key in b do
		if a[key] == nil then
			return false
		end
	end
	return true
end

local function closeTo(a: any, b: any, epsilon: number): boolean
	if typeof(a) == "number" and typeof(b) == "number" then
		return math.abs(a - b) <= epsilon
	end
	if typeof(a) == "vector" and typeof(b) == "vector" then
		return vector.magnitude(a - b) <= epsilon
	end
	return false
end

-- ---------------------------------------------------------------------------
-- expect(value):matcher(...), and expect(value).never:matcher(...)

local Expectation = {}
Expectation.__index = Expectation

local function newExpectation(value: any, negated: boolean)
	local self = setmetatable({ value = value, negated = negated }, Expectation)
	if not negated then
		rawset(self, "never", setmetatable({ value = value, negated = true }, Expectation))
	end
	return self
end

-- Raises at the caller of the matcher, so the failure points at the test line.
function Expectation:_check(passed: boolean, message: string, negatedMessage: string)
	if passed == self.negated then
		error(if self.negated then negatedMessage else message, 3)
	end
end

function Expectation:toBe(expected: any)
	self:_check(self.value == expected, `expected {describeValue(expected)}, got {describeValue(self.value)}`,
		`expected anything but {describeValue(expected)}`)
end

function Expectation:toEqual(expected: any)
	self:_check(deepEqual(self.value, expected), `expected {describeValue(expected)}, got {describeValue(self.value)}`,
		`expected a value not equal to {describeValue(expected)}`)
end

function Expectation:toBeCloseTo(expected: any, epsilon: number?)
	local tolerance = epsilon or 1e-3
	self:_check(closeTo(self.value, expected, tolerance),
		`expected {describeValue(self.value)} to be within {tolerance} of {describeValue(expected)}`,
		`expected {describeValue(self.value)} not to be within {tolerance} of {describeValue(expected)}`)
end

local function numeric(self, name: string)
	if typeof(self.value) ~= "number" then
		error(`{name} needs a number, got {describeValue(self.value)}`, 3)
	end
end

function Expectation:toBeGreaterThan(limit: number)
	numeric(self, "toBeGreaterThan")
	self:_check(self.value > limit, `expected {self.value} to be greater than {limit}`,
		`expected {self.value} not to be greater than {limit}`)
end

function Expectation:toBeGreaterThanOrEqual(limit: number)
	numeric(self, "toBeGreaterThanOrEqual")
	self:_check(self.value >= limit, `expected {self.value} to be at least {limit}`,
		`expected {self.value} to be below {limit}`)
end

function Expectation:toBeLessThan(limit: number)
	numeric(self, "toBeLessThan")
	self:_check(self.value < limit, `expected {self.value} to be less than {limit}`,
		`expected {self.value} not to be less than {limit}`)
end

function Expectation:toBeLessThanOrEqual(limit: number)
	numeric(self, "toBeLessThanOrEqual")
	self:_check(self.value <= limit, `expected {self.value} to be at most {limit}`,
		`expected {self.value} to be above {limit}`)
end

function Expectation:toBeNil()
	self:_check(self.value == nil, `expected nil, got {describeValue(self.value)}`, "expected a value, got nil")
end

function Expectation:toBeTruthy()
	self:_check(not not self.value, `expected a truthy value, got {describeValue(self.value)}`,
		`expected a falsy value, got {describeValue(self.value)}`)
end

function Expectation:toBeFalsy()
	self:_check(not self.value, `expected a falsy value, got {describeValue(self.value)}`,
		`expected a truthy value, got {describeValue(self.value)}`)
end

-- typeof(value) == kind ("number", "string", "vector", "Instance", "Color3", ...)
function Expectation:toBeA(kind: string)
	self:_check(typeof(self.value) == kind, `expected a {kind}, got {typeof(self.value)}`,
		`expected anything but a {kind}`)
end

-- A substring of a string (plain), or a value in an array/table.
function Expectation:toContain(item: any)
	local found = false
	if typeof(self.value) == "string" then
		found = string.find(self.value, tostring(item), 1, true) ~= nil
	elseif typeof(self.value) == "table" then
		for _, value in self.value do
			if value == item then
				found = true
				break
			end
		end
	else
		error(`toContain needs a string or a table, got {describeValue(self.value)}`, 3)
	end
	self:_check(found, `expected {describeValue(self.value)} to contain {describeValue(item)}`,
		`expected {describeValue(self.value)} not to contain {describeValue(item)}`)
end

function Expectation:toMatch(pattern: string)
	local text = tostring(self.value)
	self:_check(string.find(text, pattern) ~= nil, `expected {describeValue(text)} to match {describeValue(pattern)}`,
		`expected {describeValue(text)} not to match {describeValue(pattern)}`)
end

function Expectation:toHaveLength(length: number)
	self:_check(#self.value == length, `expected length {length}, got {#self.value}`,
		`expected a length other than {length}`)
end

-- The value is a function that must raise (optionally with a message
-- containing `fragment`).
function Expectation:toThrow(fragment: string?)
	if typeof(self.value) ~= "function" then
		error(`toThrow needs a function, got {describeValue(self.value)}`, 3)
	end
	local ok, message = pcall(self.value)
	local matched = not ok and (fragment == nil or string.find(tostring(message), fragment, 1, true) ~= nil)
	local wanted = if fragment then ` an error containing {describeValue(fragment)}` else " an error"
	self:_check(matched, if ok then `expected{wanted}, but it returned` else `expected{wanted}, got {describeValue(message)}`,
		`expected no error, got {describeValue(message)}`)
end

function T.expect(value: any)
	return newExpectation(value, false)
end

-- ---------------------------------------------------------------------------
-- Registration: describe blocks, hooks, tests

local Scope = {}
Scope.__index = Scope

local function newScope(name: string?, parent: any?)
	return setmetatable({ name = name, parent = parent, before = {}, after = {} }, Scope)
end

local root = newScope(nil, nil)
local current = root
local registered = {}   -- id -> test, in this VM
local ordered = {}

local function pathOf(scope): { string }
	local names = {}
	local walk = scope
	while walk do
		if walk.name then
			table.insert(names, 1, walk.name)
		end
		walk = walk.parent
	end
	return names
end

function T.describe(name: string, body: () -> ())
	assert(typeof(name) == "string", "describe(name, body): name must be a string")
	assert(typeof(body) == "function", "describe(name, body): body must be a function")
	local outer = current
	current = newScope(name, outer)
	local ok, message = pcall(body)
	current = outer
	if not ok then
		error(message, 0)
	end
end

function T.beforeEach(hook: (any) -> ())
	table.insert(current.before, hook)
end

function T.afterEach(hook: (any) -> ())
	table.insert(current.after, hook)
end

local function register(name: string, options: any, body: any, skipped: boolean)
	assert(typeof(name) == "string", "test(name, [options], body): name must be a string")
	if body == nil and (typeof(options) == "function" or (typeof(options) == "table" and getmetatable(options) == nil
		and (options.server or options.client or options.standalone or options.all))) then
		body, options = options, nil
	end
	options = options or {}
	assert(typeof(options) == "table", "test options must be a table")
	if not skipped then
		assert(typeof(body) == "function" or typeof(body) == "table",
			"test body must be a function or a { server = fn, client = fn, standalone = fn, all = fn } table")
	end
	local names = pathOf(current)
	table.insert(names, name)
	local id = table.concat(names, " > ")
	if registered[id] then
		error(`two tests are named {describeValue(id)}`, 3)
	end
	local test = { id = id, name = name, options = options, body = body, scope = current, skipped = skipped }
	registered[id] = test
	table.insert(ordered, test)
	local problem = host.register(id, options, skipped)
	if problem then
		error(problem, 3)
	end
end

-- T.test(name, [options], body)
--   body: function(t) ... end, or { server = fn, client = fn, standalone = fn, all = fn }
--   options: scenario ("standalone" | "server" | "client" | "network"), clients (network: 1..16),
--            speed ("asap" | "realtime"), timeout (simulated seconds, default 30),
--            setup ("project": startup scene + entry script, the default | "scene" | "empty"),
--            workers (physics threads, default 1: bit-reproducible)
function T.test(name: string, options: any, body: any?)
	register(name, options, body, false)
end

-- Listed and reported as skipped; never booted.
function T.skip(name: string, options: any?, body: any?)
	register(name, options, body, true)
end

-- ---------------------------------------------------------------------------
-- The context a running test gets: t

local Context = {}
Context.__index = Context

local SKIP = {}   -- sentinel raised by t:skip

function Context:expect(value: any)
	return newExpectation(value, false)
end

-- Simulated seconds, through the engine's own task scheduler.
function Context:wait(seconds: number?): number
	return task.wait(seconds or 0)
end

function Context:waitFrames(frames: number)
	for _ = 1, math.max(1, frames) do
		task.wait()
	end
end

-- Waits until predicate() returns a truthy value (checked every frame) and
-- returns it. Fails after `timeout` simulated seconds (default 10).
function Context:waitUntil(predicate: () -> any, timeout: number?, message: string?): any
	local deadline = host.time() + (timeout or 10)
	while true do
		local value = predicate()
		if value then
			return value
		end
		if host.time() >= deadline then
			error(message or `waitUntil timed out after {timeout or 10} s`, 2)
		end
		task.wait()
	end
end

-- Blocks until every participant still running this test has reached the
-- barrier of this name (a network test's server and clients line up here).
-- Barriers may be reused: each arrival waits for the matching round.
function Context:barrier(name: string, timeout: number?)
	local round = host.arrive(name)
	local deadline = host.time() + (timeout or 30)
	while not host.released(name, round) do
		if host.time() >= deadline then
			error(`barrier {describeValue(name)} timed out waiting for: {host.missing(name, round)}`, 2)
		end
		task.wait()
	end
end

-- Values shared between participants (nil, booleans, numbers, strings, vectors).
function Context:set(key: string, value: any)
	host.set(key, value)
end

function Context:get(key: string): any
	return host.get(key)
end

-- Waits for another participant to :set the key, then returns its value.
function Context:waitFor(key: string, timeout: number?): any
	local deadline = host.time() + (timeout or 10)
	while true do
		local value = host.get(key)
		if value ~= nil then
			return value
		end
		if host.time() >= deadline then
			error(`waitFor({describeValue(key)}) timed out`, 2)
		end
		task.wait()
	end
end

-- "asap" (no waiting on the clock) or "realtime"; physics and every wait
-- run on simulated time either way.
function Context:setSpeed(speed: string)
	host.setSpeed(speed)
end

-- Simulated seconds since the test started.
function Context:time(): number
	return host.time()
end

-- Renders the World from `camera` (nil = current camera) and saves it in the
-- test's output folder. Returns the file written.
function Context:screenshot(name: string, camera: any?, width: number?, height: number?): string
	assert(game.Graphics, "this engine has no graphics service")
	return game.Graphics:Screenshot(name, camera, width, height)
end

function Context:fail(message: string?)
	error(message or "failed", 2)
end

function Context:skip(reason: string?)
	error({ [SKIP] = true, reason = reason or "skipped" }, 0)
end

-- ---------------------------------------------------------------------------
-- Running the selected test (called by the runner after the file loads)

local function hooks(scope, field: string, outerFirst: boolean)
	local chain = {}
	local walk = scope
	while walk do
		table.insert(chain, walk)
		walk = walk.parent
	end
	local list = {}
	if outerFirst then
		for i = #chain, 1, -1 do
			for _, hook in chain[i][field] do
				table.insert(list, hook)
			end
		end
	else
		for i = 1, #chain do
			for j = #chain[i][field], 1, -1 do
				table.insert(list, chain[i][field][j])
			end
		end
	end
	return list
end

local function bodyFor(test, role: string)
	local body = test.body
	if typeof(body) == "function" then
		return body
	end
	return body[role] or body.all
end

local function traceback(message: any): any
	if typeof(message) == "table" and message[SKIP] then
		return message
	end
	return debug.traceback(tostring(message), 2)
end

function T._start()
	local id = host.selected()
	local test = registered[id]
	if not test then
		host.finish("fail", `the test {describeValue(id)} was not registered in this process`)
		return
	end
	local role = host.role()
	local body = bodyFor(test, role)
	if not body then
		host.finish("idle", nil)   -- nothing to run on this side
		return
	end
	local t = setmetatable({
		name = test.id,
		role = role,
		index = host.index(),
		clients = host.clients(),
		scenario = host.scenario(),
	}, Context)
	task.spawn(function()
		local ok, failure = xpcall(function()
			for _, hook in hooks(test.scope, "before", true) do
				hook(t)
			end
			body(t, t.index)
		end, traceback)
		-- afterEach runs whatever happened; its own failure is reported if the body passed.
		for _, hook in hooks(test.scope, "after", false) do
			local hookOk, hookFailure = xpcall(hook, traceback, t)
			if ok and not hookOk then
				ok, failure = false, hookFailure
			end
		end
		if ok then
			host.finish("pass", nil)
		elseif typeof(failure) == "table" and failure[SKIP] then
			host.finish("skip", failure.reason)
		else
			host.finish("fail", tostring(failure))
		end
	end)
end

return T
