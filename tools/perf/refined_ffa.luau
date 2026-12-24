--!nonstrict
-- Entry script for a copy of Human-Refined: a free-for-all of five melee fighters
-- (the bot-piloted player, three from "Free for all", one more) and two pistol shooters,
-- played through the real Game update/draw. Printed in the format tools/perf/human.py parses.
local faceSun = false
game.Graphics:SetRenderScale(1)
local window = game.WindowService
local points, pixels = window:GetSize(), window:GetFramebufferSize()
if pixels.x ~= 2560 or pixels.y ~= 1440 then
    window:SetSize(math.round(points.x * 2560 / pixels.x), math.round(points.y * 1440 / pixels.y))
end
math.randomseed(7)

local Game = require("game/main")
local Math = require("core/mathx")
local Figure = require("stand/figure")
local Fighter = require("combat/fighter")
local Brain = require("combat/brain")

local run = game:GetService("RunService")
local key = Enum.KeyCode
local input = { down = {}, pressed = {} }
function input:IsKeyDown(code) return self.down[code] == true end
function input:WasKeyPressed(code) return self.pressed[code] == true end
function input:GetMouseDelta() return Vector3.new(0, 0, 0) end
function input:SetMouseCaptured() end

-- Counted per window and cleared with it.
local count = { starts = 0, kicks = 0, hits = 0, a = 0, b = 0, churn = 0 }
local fewest = math.huge -- live fighters, the least over the window
local sim, frames, wall = 0, 0, 0
local samples = {}
local last, report

local play = Game.new()
-- Keep the shooters armed, and the fight going: the roster below replaces whoever is beaten.
play.matchWeapons = function() end
play.judge = function() end

-- The seven roles. The game's own free-for-all fills 1 to 4 (1 is the player, on a bot).
local ADDED = {
    [5] = { team = 5, name = "fifth", seed = 36, right = -1.4, ahead = 1.4 },
    [6] = { team = 6, name = "shooter a", seed = 37, right = -3, ahead = 8, gun = "a" },
    [7] = { team = 7, name = "shooter b", seed = 38, right = 3, ahead = 8, gun = "b" },
}
local roster = {} -- role -> { fighter, brain, spec }
local populated
local replaced = 0

local function watch(fighter)
    for name, key in { punch = "starts", kick = "kicks" } do
        local base = fighter[name]
        fighter[name] = function(...)
            local thrown = base(...)
            if thrown then count[key] += 1 end
            return thrown
        end
    end
end

local function enter(spec, seed)
    local combat, ground = play.combat, play.arena.ground
    local ahead = Math.forwardOf(0)
    local at = vector.cross(ahead, Math.UP) * spec.right + ahead * spec.ahead
    local figure = Figure.new({ at = Vector3.new(at.x, ground, at.z), turn = math.pi, floor = false, ground = ground })
    local fighter = combat:add(Fighter.new(figure, { team = spec.team, name = spec.name, seed = seed }))
    local brain = Brain.new(fighter, combat, { skill = 0.8, seed = seed })
    table.insert(play.brains, brain)
    if spec.gun then fighter:equip("pistol") end
    watch(fighter)
    return { fighter = fighter, brain = brain, spec = spec }
end

-- Binds everything here to the game's current combat. Runs right after every restart,
-- before anything reads a fighter: the old ones are destroyed by then.
local function populate()
    local combat = play.combat
    populated = combat
    roster = { { fighter = play.fighter } }
    watch(play.fighter)
    for i, brain in table.clone(play.brains) do
        local at = brain.fighter:position()
        watch(brain.fighter)
        roster[i + 1] = { fighter = brain.fighter, brain = brain,
            spec = { team = brain.fighter.team, name = brain.fighter.name, right = at.x, ahead = -at.z } }
    end
    assert(#roster == 4, "expected the game's four-way fight")
    for role = 5, 7 do roster[role] = enter(ADDED[role], ADDED[role].seed) end
    local hit, shot = combat.onHit, combat.onShot
    combat.onHit = function(...)
        count.hits += 1
        if hit then return hit(...) end
    end
    combat.onShot = function(shooter, ...)
        for role = 6, 7 do
            if roster[role].fighter == shooter then count[roster[role].spec.gun] += 1 end
        end
        if shot then return shot(shooter, ...) end
    end
end

-- Whoever is beaten is replaced at once by a new body in the same role. The cost stays in
-- the measured frame.
local function refill()
    if roster[1].fighter:out() then
        count.churn += 1
        play:restart()
        play.chosen = nil
        populate()
        return
    end
    for role = 2, 7 do
        local entry = roster[role]
        if entry.fighter:out() then
            count.churn += 1
            replaced += 1
            table.remove(play.brains, table.find(play.brains, entry.brain))
            if play.other == entry.fighter then play.other = nil end
            play.combat:remove(entry.fighter)
            roster[role] = enter(entry.spec, 100 + replaced)
        end
    end
end

play:choose(4)
play:autopilot(true)
play.chosen = nil
populate()

run.Heartbeat:Connect(function(dt)
    play:update(dt, input)
    table.clear(input.pressed)
    if play.combat ~= populated then
        populate()
    elseif roster[1].fighter ~= play.fighter then
        roster[1].fighter = play.fighter
        watch(play.fighter)
    end
    refill()
    local live = 0
    for role = 1, 7 do
        if not roster[role].fighter:out() then live += 1 end
    end
    fewest = math.min(fewest, live)
    if faceSun then play.arena.sky.ClockTime = 17.25 end
    -- Frame both groups.
    local centre = roster[1].fighter:position()
    local eye = centre + Vector3.new(0, 4, 9)
    game.Camera.PFrame = PFrame.new(eye, Quaternion.lookAt(centre + Vector3.new(0, 0, -4) - eye, Vector3.new(0, 1, 0)))
    local now = os.clock()
    if not last then
        local size = window:GetFramebufferSize()
        assert(size.x == 2560 and size.y == 1440, "expected a 2560x1440 framebuffer")
        last, report, sim = now, now, 0
        for name in count do count[name] = 0 end
        fewest = live
        return
    end
    table.insert(samples, (now - last) * 1000)
    last = now
    frames += 1
    if now - report >= 2 then
        local span = now - report
        wall += span
        table.sort(samples)
        print(string.format(
            "REFINED t=%.4f span=%.4f actors=%d starts=%d kicks=%d hits=%d shots_a=%d shots_b=%d churn=%d fps=%.4f p95=%.4f sim=%.5f",
            wall, span, fewest, count.starts, count.kicks, count.hits, count.a, count.b, count.churn,
            frames / span, samples[math.ceil(frames * 0.95)], sim / span))
        report, frames, sim, fewest = now, 0, 0, math.huge
        for name in count do count[name] = 0 end
        table.clear(samples)
    end
end)
run.PreSimulation:Connect(function(dt) sim += dt end)
run.PreRender:Connect(function() play:draw() end)
