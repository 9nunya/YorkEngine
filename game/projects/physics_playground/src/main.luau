-- This fixture intentionally creates its scene in Luau until scene serialization
-- and project input bindings exist. Dimensions are meters; angles are radians.
local function part(name, size, position, dynamic)
    local result = Instance.new("Part")
    result.Name = name
    result.Size = size
    result.Position = position
    if dynamic then
        result.BodyMode = "Dynamic"
        result:SetDamping(0.15, 0.25)
    end
    result.Parent = game.World
    return result
end

local function attachment(parent, offset)
    local result = Instance.new("Attachment")
    result.Position = offset
    result.Parent = parent
    return result
end

local floor = part("Floor", Vector3.new(20, 1, 20), Vector3.new(0, -0.5, 0), false)
local torso = part("Torso", Vector3.new(1, 1.5, 0.5), Vector3.new(0, 3, 0), true)
local head = part("Head", Vector3.new(0.7, 0.7, 0.7), Vector3.new(0, 4.1, 0), true)
local arm = part("Arm", Vector3.new(0.35, 1.2, 0.35), Vector3.new(0.75, 3.15, 0), true)
local leg = part("Leg", Vector3.new(0.4, 1.2, 0.4), Vector3.new(0, 1.65, 0), true)

local neck = Instance.new("BallSocketConstraint")
neck.Name = "Neck"
neck.AttachmentA = attachment(torso, Vector3.new(0, 0.75, 0))
neck.AttachmentB = attachment(head, Vector3.new(0, -0.35, 0))
neck:SetLimits(true, 0.7, -0.4, 0.4)
neck.Parent = game.World

local shoulder = Instance.new("MotorConstraint")
shoulder.Name = "Shoulder"
shoulder.AttachmentA = attachment(torso, Vector3.new(0.575, 0.5, 0))
shoulder.AttachmentB = attachment(arm, Vector3.new(-0.175, 0.35, 0))
shoulder:SetLimits(35, 15)
shoulder:SetResponse(30, 8)
shoulder:SetTarget(PFrame.new(Vector3.new(0, 0, 0), Quaternion.new(0.98, 0, 0, 0.2)))
shoulder.Parent = game.World

local hip = Instance.new("HingeConstraint")
hip.Name = "Hip"
hip.AttachmentA = attachment(torso, Vector3.new(0, -0.75, 0))
hip.AttachmentB = attachment(leg, Vector3.new(0, 0.6, 0))
hip:SetLimits(true, -0.8, 0.8)
hip.Parent = game.World

-- Give the assembled mannequin initial motion; joint motors continue driving it.
torso:ApplyImpulse(Vector3.new(0.5, 0, 0))
