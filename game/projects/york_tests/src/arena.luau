--!context shared
-- The play area: a static floor, lit from above.
local arena = {}

arena.FLOOR_TOP = 0.5

function arena.build()
	local floor = Instance.new("Part")
	floor.Name = "Floor"
	floor.Size = Vector3.new(60, 1, 60)
	floor.Position = Vector3.new(0, 0, 0)
	floor.BodyMode = "Static"
	floor.Color = Color3.new(0.35, 0.38, 0.42)
	floor.Parent = game.World

	local light = Instance.new("Light")
	light.Name = "Sun"
	light.Parent = game.World
	return floor
end

-- A dynamic ball dropped from `height` metres above the floor.
function arena.dropBall(name: string, x: number, height: number, color: Color3?)
	local ball = Instance.new("Part")
	ball.Name = name
	ball.Shape = "Ball"
	ball.Size = Vector3.new(1, 1, 1)
	ball.BodyMode = "Dynamic"
	ball.Color = color or Color3.new(0.9, 0.3, 0.2)
	ball.Position = Vector3.new(x, arena.FLOOR_TOP + height, 0)
	ball.Parent = game.World
	return ball
end

return arena
