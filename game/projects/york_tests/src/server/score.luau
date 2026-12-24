--!context server
-- Authoritative scores: only a server (or a local game) may load this.
local score = {}
local points: { [string]: number } = {}

function score.award(player: string, amount: number)
	assert(amount > 0, "awards are positive")
	points[player] = (points[player] or 0) + amount
	return points[player]
end

function score.get(player: string): number
	return points[player] or 0
end

return score
