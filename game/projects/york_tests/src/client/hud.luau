--!context client
-- What a player sees: only a client (or a local game) may load this.
local hud = {}

function hud.label(points: number): string
	return `Score: {points}`
end

return hud
