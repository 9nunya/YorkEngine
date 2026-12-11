-- Does not load: the runner reports it as a failure of the file itself.
local T = require("york/test")
T.test("bad option", { scenario = "moon" }, function() end)
