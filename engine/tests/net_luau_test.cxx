// game.Net from Luau: typed events, a yielding function call, validation at the send site.
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "engine/core/engine.hxx"
#include "engine/scripting/luau_runtime.hxx"

namespace {
    void check(const bool ok, const std::string &what) { if (!ok) throw std::runtime_error(what); }
}

int main() {
    try {
        using namespace york::engine;
        Engine engine{EngineConfig{.windowVisible = false, .headless = true, .headlessTickRate = 120.0}};
        engine.initialize();
        std::vector<std::string> out;
        engine.setPrintHandler([&](std::string_view line) { out.emplace_back(line); std::cout << "  luau> " << line << '\n'; });
        const std::string failure = engine.scripting().execute(R"(
            local Net = game.Net
            local Chat = Net.Event("Chat", { Direction = "ClientToServer", Args = { text = Net.String(16) } })
            local Add = Net.Function("Add", { Direction = "ClientToServer",
                Args = { a = Net.Int(-100, 100), b = Net.Int(-100, 100) }, Returns = Net.Int(-200, 200) })
            local Tick = Net.Event("Tick", { Direction = "ServerToClient",
                Args = { n = Net.UInt(1000), where = Net.Vector3(100, 0.1), tags = Net.Array(Net.String(8), 4) } })
            local Spawned = Net.Event("Spawned", { Direction = "ServerToClient", Args = { thing = Net.Instance(), label = Net.String(8) } })
            Spawned.OnClientEvent:Connect(function(args) print("spawned", args.thing and args.thing.Name or "nil", args.label) end)
            Chat.OnServerEvent:Connect(function(player, args) print("chat", player.Name, args.text) end)
            Add.OnServerInvoke = function(player, args) return args.a + args.b end
            Tick.OnClientEvent:Connect(function(args) print("tick", args.n, #args.tags, args.tags[2]) end)
            Net.PlayerAdded:Connect(function(player)
                print("joined", player.Name, Net.GetRole())
                Tick:FireClient(player, { n = 5, where = vector.create(1, 2, 3), tags = { "a", "b" } })
                local part = Instance.new("Part"); part.Name = "Crate"; part.Parent = game.World
                print("fireinstance", Spawned:FireClient(player, { thing = part, label = "ref" }) == nil)
                Chat:FireServer({ text = "hi" })
                local ok, err = pcall(function() Chat:FireServer({ text = string.rep("x", 40) }) end)
                print("toolong", ok, err ~= nil)
                local ok2 = pcall(function() Tick:FireServer({}) end)
                print("wrongdirection", ok2)
                task.spawn(function()
                    local sum, why = Add:InvokeServer({ a = 20, b = 22 })
                    print("sum", sum, why)
                end)
            end)
        )", "net_luau");
        check(failure.empty(), "script: " + failure);
        NetworkService::Config config;   // Standalone: no sockets
        check(engine.network()->start(config, 0.0).ok, "network start");
        for (int i = 0; i < 20; ++i) engine.step(1.0f / 60.0f);
        const auto has = [&](const std::string &needle) {
            for (const auto &l : out) if (l.find(needle) != std::string::npos) return true;
            return false;
        };
        check(has("joined\tPlayer\tStandalone"), "PlayerAdded did not fire with the local player");
        check(has("chat\tPlayer\thi"), "the typed event did not arrive");
        check(has("tick\t5\t2\tb"), "the server-to-client event did not arrive with its array");
        check(has("toolong\tfalse\ttrue"), "an oversize string was not rejected at the sender");
        check(has("wrongdirection\tfalse"), "a client firing a server packet was not rejected");
        check(has("spawned\tCrate\tref"), "an event carrying an Instance was dropped in Standalone");
        check(has("sum\t42\tnil"), "the yielding function call did not return 42");
        // Strict net mode: a client-context script may not change a replicated instance it does not own.
        engine.scripting().setStrictNet(true);
        const std::string setup = engine.scripting().execute(R"(
            local part = Instance.new("Part"); part.Name = "Authority"; part.Parent = game.World
        )", "make_part.luau");
        check(setup.empty(), "setup: " + setup);
        engine.step(1.0f / 60.0f);
        const std::string denied = engine.scripting().execute(R"(--!context client
            local part = game.World:FindFirstChild("Authority")
            local ok, err = pcall(function() part.Name = "Hacked" end)
            print("clientwrite", ok, string.find(tostring(err), "strict net mode") ~= nil, part.Name)
            local ok3, err3 = pcall(function() part:Destroy() end)
            print("clientdestroy", ok3, string.find(tostring(err3), "strict net mode") ~= nil)
            -- Its own instance stays writable and destroyable even once parented into the replicated World.
            local mine = Instance.new("Part"); mine.Name = "Mine"; mine.Parent = game.World
            local ok4 = pcall(function() mine.Name = "StillMine" end)
            print("ownmadewrite", ok4, mine.Name)
            mine:Destroy()
            local local_part = Instance.new("Part"); local_part.Parent = nil
            local ok2 = pcall(function() local_part.Name = "fine" end)
            print("unparentedwrite", ok2)
        )", "client_script.luau");
        check(denied.empty(), "client script: " + denied);
        const std::string allowed = engine.scripting().execute(R"(--!context server
            local part = game.World:FindFirstChild("Authority")
            part.Name = "ServerChanged"
            print("serverwrite", part.Name)
        )", "server_script.luau");
        check(allowed.empty(), "server script: " + allowed);
        check(has("clientwrite\tfalse\ttrue\tAuthority"), "a client script changed a server-owned instance in Standalone");
        check(has("clientdestroy\tfalse\ttrue"), "a client script destroyed a server-owned instance");
        check(has("ownmadewrite\ttrue\tStillMine"), "a client script could not write the instance it created itself");
        check(has("serverwrite\tServerChanged"), "a server script was refused");
        engine.scripting().setStrictNet(false);
        const std::string lax = engine.scripting().execute(R"(--!context client
            game.World:FindFirstChild("ServerChanged").Name = "ClientChanged"
            print("laxwrite", game.World:FindFirstChild("ClientChanged") ~= nil)
        )", "lax_client.luau");
        check(lax.empty() && has("laxwrite\ttrue"), "turning strict mode off did not allow the write");
        std::cout << "net luau ok\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
}
