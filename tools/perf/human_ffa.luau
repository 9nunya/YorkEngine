--!nonstrict
-- Run as the entry script of a copy of Human's Park project.
-- The window is in points on Retina displays. Size it in backing pixels.
local faceSun = false
game.Graphics:SetRenderScale(1)
local window = game.WindowService
local points, pixels = window:GetSize(), window:GetFramebufferSize()
if pixels.x ~= 2560 or pixels.y ~= 1440 then
    window:SetSize(math.round(points.x * 2560 / pixels.x), math.round(points.y * 1440 / pixels.y))
end
math.randomseed(7)
require("main")
local session = require("game/session")
local roam, director = session.roam, session.director
local Math = require("core/mathx")
local run = game:GetService("RunService")
local fighters = { roam.player }
local melee = 5
local shots, strikes, sim, frames = 0, 0, 0, 0
local samples = {}
local last, report, centre, forward, right
local wall = 0
table.insert(require("items/weapon").fireListeners, function() shots += 1 end)
require("combat/impacts").onStrike(function() strikes += 1 end)
run.PreSimulation:Connect(function(dt) sim += dt end)
local player = roam.player
player.actions = require("input/actions").virtual()
player.controller = require("control/controller").new(player.actions)
player.brain = require("ai/npc").new({ nav = roam.nav, skill = 0.7, aggression = 0.9 })
roam.roster.profile = true

-- Replace random encounters with a fixed cast. Use the normal NPC factory,
-- clothing queue, AI, world and roster phases. Stagger spawns across frames.
function director:update(dt, dark)
    self.clock += dt
    self.dark = dark
    local dress = table.remove(self.dressQueue, 1)
    if dress then dress.character:wear(dress.items) end
    if not player.character.body then return end
    if not centre then
        forward = Math.forwardOf(player.character.reference.yaw)
        -- In Park the sun is just south of west at 17:15.
        if faceSun then forward = vector.normalize(Vector3.new(-1, 0, 0.11)) end
        right = Math.rightOf(Math.yawOf(forward))
        centre = player.character:focus() + forward * 2
    end
    local i = #fighters + 1
    if i <= melee + 2 then
        local a = (i - 1) * math.pi * 2 / melee
        local offset = if i <= melee then (right * math.sin(a) - forward * math.cos(a)) * 2
            else forward * 9 + right * (if i == melee + 1 then -6 else 6)
        local rec = assert(self:spawn({ position = centre + offset, yaw = Math.yawOf(-offset),
            kind = "thug", passive = false, aggression = 0.9 }))
        table.insert(fighters, rec.fighter)
        return
    end
    for k, f in fighters do
        local c = f.character
        if c.damage:knockedOut() or c.damage.dead then
            c:reset()
            f.brain:setMode("idle")
        elseif c.body then
            if k > melee then
                if f.brain.mode ~= "shoot" then
                    f.brain:setMode("shoot", { target = fighters[2 * melee + 3 - k], range = 30 })
                end
            else
                local best, cost = nil, math.huge
                for j = 1, melee do
                    local other = fighters[j]
                    if other ~= f and other.character.body and not other.character.damage:knockedOut() then
                        local d = vector.magnitude(other.character:focus() - c:focus())
                        if other == f.brain.target then d *= 0.8 end
                        if d < cost then best, cost = other, d end
                    end
                end
                if best and (f.brain.target ~= best or f.brain.mode ~= "fight") then
                    f.brain:setMode("fight", { target = best })
                end
            end
        end
    end
end

run.Heartbeat:Connect(function()
    if not centre then return end
    if faceSun then roam.hours = 17.25 end
    local eye = centre - forward * 9 + Vector3.new(0, if faceSun then 1.2 else 4, 0)
    game.Camera.PFrame = PFrame.new(eye, Quaternion.lookAt(centre + forward * 2 - eye, Vector3.new(0, 1, 0)))
    if #fighters < melee + 2 then return end
    local now = os.clock()
    if not last then
        local size = window:GetFramebufferSize()
        assert(size.x == 2560 and size.y == 1440, "expected a 2560x1440 framebuffer")
        last, report, sim = now, now, 0
        return
    end
    table.insert(samples, (now - last) * 1000)
    last = now
    frames += 1
    if now - report >= 2 then
        local span = now - report
        wall += span
        table.sort(samples)
        local perFrame, perTick = roam.roster:costs()
        print(string.format("FFA t=%.1f actors=%d strikes=%d shots=%d fps=%.1f p95=%.2fms sim=%.3fx roster=%.2fms/frame+%.3fms/tick",
            wall, #fighters, strikes, shots, frames / span, samples[math.ceil(frames * 0.95)], sim / span, perFrame or -1, perTick or -1))
        report, frames, sim = now, 0, 0
        table.clear(samples)
    end
end)
