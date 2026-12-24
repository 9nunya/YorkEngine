--!context shared
-- Entry point of the york_tests sample: a game small enough to read in one
-- sitting, with a shared, a server-only and a client-only half so the test
-- files in tests/ can show every scenario the runner offers.
local arena = require("arena")

local Net = game.Net
-- A client is sent the World by its server; everyone else builds it.
if not Net or Net.GetRole() ~= "Client" then
	arena.build()
end
